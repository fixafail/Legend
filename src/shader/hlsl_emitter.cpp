#include "shader/hlsl_emitter.h"
#include "shader/hlsl_alu_helpers.h"
#include "shader/net_report.h"
#include "shader/wave64_classifier.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <sstream>
#include <string_view>
#include <vector>

namespace xsx::shader {

namespace {

std::string UpperAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    }
    return s;
}

const char* ComponentScalarType(std::uint32_t comp_type) noexcept {
    switch (comp_type) {
        case 1: return "uint";
        case 2: return "int";
        default: return "float";
    }
}

int MaskChannelCount(std::uint8_t mask) noexcept {
    int cnt = 0;
    for (int i = 0; i < 4; ++i) {
        if (mask & (1u << i)) ++cnt;
    }
    return (std::max)(1, cnt);
}

int PopCountMaskBefore(std::uint8_t mask, int chan) noexcept {
    int cnt = 0;
    for (int i = 0; i < chan && i < 4; ++i) {
        if ((mask & (1u << i)) != 0u) ++cnt;
    }
    return cnt;
}

struct SpiPsInputLayout {
    // Sample, center, centroid, indexed first by perspective/affine mode.
    int bary_vgpr[2][3] = {{-1, -1, -1}, {-1, -1, -1}};
    int pos_vgpr[4] = {-1, -1, -1, -1};
    int front_face_vgpr = -1;
    int sample_cov_vgpr = -1;
    std::uint32_t total_vgprs = 0u;
};

SpiPsInputLayout ComputeSpiPsInputLayout(std::uint32_t spi_addr) noexcept {
    SpiPsInputLayout lay{};
    std::uint32_t v = 0u;
    auto add_bary_pairs = [&](unsigned mode, unsigned shift) {
        for (unsigned i = 0; i < 3; ++i) {
            if (spi_addr & (1u << (shift + i))) {
                lay.bary_vgpr[mode][i] = static_cast<int>(v);
                v += 2;
            }
        }
    };
    add_bary_pairs(0, 0);
    if (spi_addr & 0x0008u) v += 3u; // PERSP_PULL_MODEL_ENA
    add_bary_pairs(1, 4);
    if (spi_addr & 0x0080u) v += 1u; // LINE_STIPPLE_TEX_ENA
    if (spi_addr & 0x0100u) lay.pos_vgpr[0] = static_cast<int>(v++); // POS_X_FLOAT_ENA
    if (spi_addr & 0x0200u) lay.pos_vgpr[1] = static_cast<int>(v++); // POS_Y_FLOAT_ENA
    if (spi_addr & 0x0400u) lay.pos_vgpr[2] = static_cast<int>(v++); // POS_Z_FLOAT_ENA
    if (spi_addr & 0x0800u) lay.pos_vgpr[3] = static_cast<int>(v++); // POS_W_FLOAT_ENA
    if (spi_addr & 0x1000u) lay.front_face_vgpr = static_cast<int>(v++); // FRONT_FACE_ENA
    if (spi_addr & 0x2000u) v += 1u; // ANCILLARY_ENA
    if (spi_addr & 0x4000u) lay.sample_cov_vgpr = static_cast<int>(v++); // SAMPLE_COVERAGE_ENA
    if (spi_addr & 0x8000u) v += 1u; // POS_FIXED_PT_ENA
    lay.total_vgprs = v;
    return lay;
}

std::string HlslVectorType(std::uint32_t comp_type, std::uint8_t mask) {
    const char* base = ComponentScalarType(comp_type);
    const int n = MaskChannelCount(mask);
    if (n == 1) return base;
    return std::string(base) + std::to_string(n);
}

bool IsDepthSemantic(const std::string& upper) {
    return upper == "SV_DEPTH" || upper == "SV_DEPTHGREATEREQUAL" || upper == "SV_DEPTHLESSEQUAL";
}

std::string ResolveSemantic(const SignatureElement& el, bool is_input, ShaderStage stage) {
    const std::string up = UpperAscii(el.semantic_name);
    if (up.rfind("SV_", 0) == 0) {
        if (up == "SV_POSITION" || up == "SV_TARGET" || up == "SV_VERTEXID" ||
            up == "SV_INSTANCEID" || IsDepthSemantic(up) || up == "SV_ISFRONTFACE") {
            return el.semantic_name;
        }
    }
    if (el.system_value == 1u) return "SV_Position";
    if (el.system_value == 6u) return "SV_VertexID";
    if (el.system_value == 8u) return "SV_InstanceID";
    if (el.system_value == 64u) return "SV_Target";
    if (el.system_value == 65u) return "SV_Depth";
    if (el.system_value == 67u) return "SV_DepthGreaterEqual";
    if (el.system_value == 68u) return "SV_DepthLessEqual";
    if (el.system_value == 66u) return "SV_Coverage";
    if (el.system_value == 9u) return "SV_IsFrontFace";
    if (!is_input && stage == ShaderStage::Vertex && el.register_index == 0u && up == "POSITION") {
        return "SV_Position";
    }
    if (!is_input && stage == ShaderStage::Pixel && (up == "SV_TARGET" || up == "COLOR")) {
        return "SV_Target";
    }
    return el.semantic_name;
}

std::string ZeroInitExpr(std::uint32_t comp_type, std::uint8_t mask) {
    const int n = MaskChannelCount(mask);
    const std::string ty = HlslVectorType(comp_type, mask);
    if (n == 1) return (comp_type == 1u) ? "0u" : ((comp_type == 2u) ? "0" : "0.0f");
    return "(" + ty + ")0";
}

std::string DefaultInitExpr(const SignatureElement& el, bool is_pos) {
    const int n = MaskChannelCount(el.mask);
    if (is_pos && n == 4) return "float4(0.0f, 0.0f, 0.0f, 1.0f)";
    return ZeroInitExpr(el.NativeType(), el.NativeMask());
}

struct DeclResourceInfo {
    std::string hlsl_name;
    PsvResourceType res_type = PsvResourceType::Invalid;
    std::uint32_t res_kind = 0;
    std::uint32_t space = 0;
    std::uint32_t reg = 0;
    std::uint32_t byte_stride = 4u;
    bool is_root_constant = false;
    std::uint32_t rc_num_dwords = 0u;
};

enum class HeapPtrKind : std::uint8_t {
    None = 0,
    ResHeap32B = 1,
    SampHeap16B = 2
};

struct SgprProvenance {
    // For heap-indexed RAW reads the SRV/UAV class is part of the native handle.
    // Unlike the weak layout hints below, accept it only when all reachable
    // predecessors agree. Values 1..128 identify the original root table SGPR.
    static constexpr std::uint8_t raw_uav = 129;
    static constexpr std::uint8_t image_uav = 130;
    std::array<std::uint8_t, 128> raw_sources{};
    bool has_raw_sources = false;
    bool IsRawUav(unsigned reg) const noexcept {
        return has_raw_sources && reg < raw_sources.size() && raw_sources[reg] == raw_uav;
    }
    bool IsImageUav(unsigned reg) const noexcept {
        return has_raw_sources && reg < raw_sources.size() && raw_sources[reg] == image_uav;
    }
    std::array<int, 128> table_base_sgpr{};
    std::array<int, 128> loaded_rsrc_idx{};
    std::array<HeapPtrKind, 128> heap_base_kind{};
    std::array<HeapPtrKind, 128> loaded_desc_kind{};
    std::array<std::uint8_t, 128> loaded_res_kind{};
    std::array<std::uint16_t, 128> loaded_byte_stride{};
    std::array<std::uint16_t, 128> loaded_rsrc_class{};
    std::array<bool, 128> is_pc_pool{};
    std::array<bool, 128> is_spilled_ptr{};
    // Heap bases the compiler spilled to a VGPR lane (v_writelane_b32) and reloads with
    // v_readlane_b32. Key = vgpr * 64 + lane + 1; 0 marks a free slot.
    static constexpr std::size_t kSpillSlots = 32;
    std::array<std::uint16_t, kSpillSlots> spill_key{};
    std::array<HeapPtrKind, kSpillSlots> spill_kind{};

    HeapPtrKind SpillKind(unsigned vgpr, unsigned lane) const noexcept {
        const auto key = static_cast<std::uint16_t>(vgpr * 64u + (lane & 63u) + 1u);
        for (std::size_t i = 0; i < kSpillSlots; ++i)
            if (spill_key[i] == key) return spill_kind[i];
        return HeapPtrKind::None;
    }
    void ClearSpills(unsigned vgpr, unsigned count) noexcept {
        for (std::size_t i = 0; i < kSpillSlots; ++i) {
            if (!spill_key[i]) continue;
            const unsigned v = (spill_key[i] - 1u) / 64u;
            if (v >= vgpr && v < vgpr + count) spill_key[i] = 0;
        }
    }
    bool SetSpill(unsigned vgpr, unsigned lane, HeapPtrKind kind) noexcept {
        const auto key = static_cast<std::uint16_t>(vgpr * 64u + (lane & 63u) + 1u);
        for (std::size_t i = 0; i < kSpillSlots; ++i) {
            if (spill_key[i] == key) {
                if (kind == HeapPtrKind::None) spill_key[i] = 0;
                else spill_kind[i] = kind;
                return true;
            }
        }
        if (kind == HeapPtrKind::None) return true;
        for (std::size_t i = 0; i < kSpillSlots; ++i) {
            if (!spill_key[i]) {
                spill_key[i] = key;
                spill_kind[i] = kind;
                return true;
            }
        }
        return false;
    }

    SgprProvenance() noexcept {
        table_base_sgpr.fill(-1);
        loaded_rsrc_idx.fill(-1);
        heap_base_kind.fill(HeapPtrKind::None);
        loaded_desc_kind.fill(HeapPtrKind::None);
        loaded_res_kind.fill(0u);
        loaded_byte_stride.fill(0u);
        loaded_rsrc_class.fill(0u);
        is_pc_pool.fill(false);
        is_spilled_ptr.fill(false);
    }

    bool MergeFrom(const SgprProvenance& other) noexcept {
        bool changed = false;
        if (other.has_raw_sources) {
            if (!has_raw_sources) {
                raw_sources = other.raw_sources;
                has_raw_sources = changed = true;
            } else if (raw_sources != other.raw_sources) {
                for (size_t i = 0; i < raw_sources.size(); ++i) {
                    if (raw_sources[i] && raw_sources[i] != other.raw_sources[i]) {
                        raw_sources[i] = 0;
                        changed = true;
                    }
                }
            }
        }
        for (std::size_t i = 0; i < 128u; ++i) {
            if (table_base_sgpr[i] == -1 && other.table_base_sgpr[i] >= 0) {
                table_base_sgpr[i] = other.table_base_sgpr[i];
                changed = true;
            }
            if (loaded_rsrc_idx[i] == -1 && other.loaded_rsrc_idx[i] >= 0) {
                loaded_rsrc_idx[i] = other.loaded_rsrc_idx[i];
                changed = true;
            }
            if (heap_base_kind[i] == HeapPtrKind::None && other.heap_base_kind[i] != HeapPtrKind::None) {
                heap_base_kind[i] = other.heap_base_kind[i];
                changed = true;
            }
            if (loaded_desc_kind[i] == HeapPtrKind::None && other.loaded_desc_kind[i] != HeapPtrKind::None) {
                loaded_desc_kind[i] = other.loaded_desc_kind[i];
                changed = true;
            }
            if (loaded_res_kind[i] == 0u && other.loaded_res_kind[i] != 0u) {
                loaded_res_kind[i] = other.loaded_res_kind[i];
                changed = true;
            }
            if (loaded_byte_stride[i] == 0u && other.loaded_byte_stride[i] != 0u) {
                loaded_byte_stride[i] = other.loaded_byte_stride[i];
                changed = true;
            }
            if (loaded_rsrc_class[i] == 0u && other.loaded_rsrc_class[i] != 0u) {
                loaded_rsrc_class[i] = other.loaded_rsrc_class[i];
                changed = true;
            }
            if (!is_pc_pool[i] && other.is_pc_pool[i]) {
                is_pc_pool[i] = true;
                changed = true;
            }
            if (!is_spilled_ptr[i] && other.is_spilled_ptr[i]) {
                is_spilled_ptr[i] = true;
                changed = true;
            }
        }
        for (std::size_t i = 0; i < kSpillSlots; ++i) {
            if (!other.spill_key[i]) continue;
            const unsigned v = (other.spill_key[i] - 1u) / 64u, lane = (other.spill_key[i] - 1u) % 64u;
            if (SpillKind(v, lane) == HeapPtrKind::None && SetSpill(v, lane, other.spill_kind[i])) changed = true;
        }
        return changed;
    }
};

int FindDeclResource(const std::vector<DeclResourceInfo>& list,
                     std::uint32_t rsrc_class,
                     std::uint32_t space,
                     std::uint32_t reg) noexcept {
    for (std::size_t i = 0; i < list.size(); ++i) {
        const auto& d = list[i];
        if (d.space != space || d.reg != reg) continue;
        if (rsrc_class == 0x302u || rsrc_class == 0x002u) {
            if (d.res_type == PsvResourceType::Cbv) return static_cast<int>(i);
        } else if (rsrc_class == 0x300u || rsrc_class == 0x100u) {
            if (d.res_type == PsvResourceType::SrvTyped || d.res_type == PsvResourceType::SrvRaw ||
                d.res_type == PsvResourceType::SrvStructured) {
                return static_cast<int>(i);
            }
        } else if (rsrc_class == 0x303u) {
            if (d.res_type == PsvResourceType::UavTyped || d.res_type == PsvResourceType::UavRaw ||
                d.res_type == PsvResourceType::UavStructured || d.res_type == PsvResourceType::UavStructuredWithCounter) {
                return static_cast<int>(i);
            }
        } else if (rsrc_class == 0x401u) {
            if (d.res_type == PsvResourceType::Sampler) return static_cast<int>(i);
        }
    }
    return -1;
}

// UAV shape of a descriptor-table binding. Loose FSPX programs carry no PSV, so their DXIL resource
// kind is 0; the root ABI then derives the resource type from the descriptor size (a 4-dword V# is
// a buffer, UavRaw; an 8-dword T# an image, UavTyped). The runtime materializes guest buffer UAVs as
// raw UAVs, so every access to such a slot must use the RW view type the slot holds.
bool IsRawUavBinding(const ScarlettTableBinding& b) noexcept {
    if (b.rsrc_class != 0x303u) return false;
    if (b.psv_res_kind == 11u || b.psv_res_kind == 12u) return true;
    return b.psv_res_kind == 0u && b.psv_res_type == static_cast<std::uint32_t>(PsvResourceType::UavRaw);
}

bool IsImageUavBinding(const ScarlettTableBinding& b) noexcept {
    if (b.rsrc_class != 0x303u) return false;
    if (b.psv_res_kind >= 1u && b.psv_res_kind <= 9u) return true;
    return b.psv_res_kind == 0u && b.psv_res_type == static_cast<std::uint32_t>(PsvResourceType::UavTyped);
}

// Stores and atomics that reach memory outside the work-group's LDS (buffers, images, global/flat).
bool WritesGlobalMemory(const Rdna2Instruction& ins) noexcept {
    switch (ins.encoding) {
        case InstEncoding::Mubuf:
        case InstEncoding::Mtbuf:
        case InstEncoding::Mimg:
        case InstEncoding::Global:
        case InstEncoding::Flat:
            return ins.mnemonic.find("store") != std::string::npos || ins.mnemonic.find("atomic") != std::string::npos;
        default:
            return false;
    }
}

// Index into the scalar register file of an SGPR or VCC operand, -1 for anything else. VCC is the
// SGPR pair s106:s107; compilers use it as an ordinary pair (also for 64-bit addresses).
int ScalarRegIndex(const Rdna2Operand& op) noexcept {
    const bool scalar = op.kind == OperandKind::Sgpr || op.kind == OperandKind::SpecialVccLo ||
                        op.kind == OperandKind::SpecialVccHi;
    return (scalar && op.reg_index >= 0 && op.reg_index < 128) ? op.reg_index : -1;
}

// Descriptor slots one s_load_dwordx4/x8/x16 reads from a descriptor heap or table: resource
// descriptors take 32-byte slots (a V# fills the first half of its slot), samplers 16-byte slots.
struct DescriptorLoadSlots {
    std::uint32_t slot_dwords = 0u; // 0: not a descriptor load
    std::uint32_t slots = 0u;
    unsigned shift = 0u;            // log2 of the slot size in bytes
};

DescriptorLoadSlots DescriptorSlotsOfLoad(std::uint32_t smem_opcode, HeapPtrKind base_kind) noexcept {
    std::uint32_t dwords = 0u;
    if (smem_opcode == 2u) dwords = 4u;
    else if (smem_opcode == 3u) dwords = 8u;
    else if (smem_opcode == 4u) dwords = 16u;
    if (dwords == 0u || base_kind == HeapPtrKind::None) return {};
    const bool samplers = base_kind == HeapPtrKind::SampHeap16B;
    const std::uint32_t slot_dwords = samplers ? 4u : 8u;
    return {slot_dwords, (std::max)(1u, dwords / slot_dwords), samplers ? 4u : 5u};
}

void ClearScalarProvenance(SgprProvenance& prov, const Rdna2Operand& op) noexcept {
    const int first = ScalarRegIndex(op);
    if (first < 0) return;
    const std::uint32_t w = (std::max<std::uint8_t>)(1u, op.reg_width);
    for (std::uint32_t k = 0u; k < w && static_cast<std::size_t>(first) + k < 128u; ++k) {
        const auto di = static_cast<std::size_t>(first) + k;
        prov.table_base_sgpr[di] = -1;
        prov.loaded_rsrc_idx[di] = -1;
        prov.heap_base_kind[di] = HeapPtrKind::None;
        prov.loaded_desc_kind[di] = HeapPtrKind::None;
        prov.loaded_res_kind[di] = 0u;
        prov.loaded_byte_stride[di] = 0u;
        prov.loaded_rsrc_class[di] = 0u;
        prov.is_pc_pool[di] = false;
        prov.is_spilled_ptr[di] = false;
    }
}

void StepProvenanceForInst(const Rdna2Instruction& ins,
                           const ParsedShaderContainer& container,
                           const std::vector<DeclResourceInfo>& decl_resources,
                           SgprProvenance& prov) noexcept {
    // A secondary scalar destination (VOP3B, VOP2 carry-out) replaces what that pair held.
    ClearScalarProvenance(prov, ins.sdst);
    const int dst_reg = ScalarRegIndex(ins.dst);
    const int src0_reg = ScalarRegIndex(ins.src0);
    if (prov.has_raw_sources && dst_reg >= 0) {
        const auto dest = static_cast<unsigned>(dst_reg);
        const auto count = (std::min)(128u - dest, (std::max)(1u, unsigned(ins.dst.reg_width)));
        std::array<std::uint8_t, 16> value{};
        if ((ins.mnemonic == "s_mov_b32" || ins.mnemonic == "s_mov_b64") && src0_reg >= 0) {
            const auto src = static_cast<unsigned>(src0_reg);
            value[0] = prov.raw_sources[src];
            if (count == 2 && src < 127) value[1] = prov.raw_sources[src + 1];
        } else if (ins.encoding == InstEncoding::Smem && ins.opcode >= 2 && ins.opcode <= 4 &&
                   (ins.smem_soffset == 0x7c || ins.smem_soffset == 0x7d) &&
                   ins.smem_offset_signed >= 0 && !(ins.smem_imm_offset % 32) &&
                   ins.mem_srsrc < prov.raw_sources.size()) {
            const auto table = prov.raw_sources[ins.mem_srsrc];
            if (table && table <= 128) {
                // Resource tables only (32-byte slots); an x16 load covers two slots.
                for (unsigned j = 0; j * 8u < count && j < 2u; ++j) {
                    const auto* binding = container.root_abi.FindTableBinding(table - 1u, ins.smem_imm_offset / 4u + j * 8u);
                    if (binding && IsRawUavBinding(*binding)) value[j * 8u] = SgprProvenance::raw_uav;
                    else if (binding && IsImageUavBinding(*binding)) value[j * 8u] = SgprProvenance::image_uav;
                }
            }
        }
        std::fill_n(prov.raw_sources.begin() + dest, count, std::uint8_t{});
        for (unsigned k = 0; k < count && k < value.size(); ++k) prov.raw_sources[dest + k] = value[k];
    }
    // A heap base the compiler spills to a VGPR lane keeps its kind through the reload.
    const auto constant_lane = [](const Rdna2Operand& op, unsigned& lane) noexcept {
        if (op.kind == OperandKind::InlineInt && op.reg_index >= 0) lane = static_cast<unsigned>(op.reg_index);
        else if (op.kind == OperandKind::Literal32) lane = op.literal_u32;
        else return false;
        return true;
    };
    if (ins.mnemonic == "v_writelane_b32" && ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0) {
        const auto vgpr = static_cast<unsigned>(ins.dst.reg_index);
        unsigned lane = 0u;
        if (constant_lane(ins.src1, lane)) {
            prov.SetSpill(vgpr, lane, src0_reg >= 0 ? prov.heap_base_kind[static_cast<std::size_t>(src0_reg)] : HeapPtrKind::None);
        } else {
            prov.ClearSpills(vgpr, 1u);
        }
        return;
    }
    if (ins.mnemonic == "v_readlane_b32" && dst_reg >= 0 && ins.src0.kind == OperandKind::Vgpr && ins.src0.reg_index >= 0) {
        unsigned lane = 0u;
        const auto kind = constant_lane(ins.src1, lane)
            ? prov.SpillKind(static_cast<unsigned>(ins.src0.reg_index), lane) : HeapPtrKind::None;
        const auto di = static_cast<std::size_t>(dst_reg);
        prov.table_base_sgpr[di] = -1;
        prov.loaded_rsrc_idx[di] = -1;
        prov.heap_base_kind[di] = kind;
        prov.loaded_desc_kind[di] = HeapPtrKind::None;
        prov.loaded_res_kind[di] = 0u;
        prov.loaded_byte_stride[di] = 0u;
        prov.loaded_rsrc_class[di] = 0u;
        prov.is_pc_pool[di] = false;
        prov.is_spilled_ptr[di] = false;
        return;
    }
    if (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0)
        prov.ClearSpills(static_cast<unsigned>(ins.dst.reg_index), (std::max<unsigned>)(1u, ins.dst.reg_width));


    if (ins.encoding == InstEncoding::Sop1) {
        if (ins.mnemonic == "s_getpc_b64" && ins.dst.kind == OperandKind::Sgpr &&
            ins.dst.reg_index >= 0 && ins.dst.reg_index + 1 < 128) {
            const auto di = static_cast<std::size_t>(ins.dst.reg_index);
            prov.table_base_sgpr[di] = prov.table_base_sgpr[di + 1u] = -1;
            prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[di + 1u] = -1;
            prov.heap_base_kind[di] = prov.heap_base_kind[di + 1u] = HeapPtrKind::None;
            prov.loaded_desc_kind[di] = prov.loaded_desc_kind[di + 1u] = HeapPtrKind::None;
            prov.loaded_res_kind[di] = prov.loaded_res_kind[di + 1u] = 0u;
            prov.loaded_byte_stride[di] = prov.loaded_byte_stride[di + 1u] = 0u;
            prov.loaded_rsrc_class[di] = prov.loaded_rsrc_class[di + 1u] = 0u;
            prov.is_pc_pool[di] = true;
            prov.is_pc_pool[di + 1u] = true;
            prov.is_spilled_ptr[di] = prov.is_spilled_ptr[di + 1u] = false;
            return;
        }
        if (ins.mnemonic == "s_mov_b32" && dst_reg >= 0) {
            const auto di = static_cast<std::size_t>(dst_reg);
            if (src0_reg >= 0) {
                const auto si = static_cast<std::size_t>(src0_reg);
                prov.table_base_sgpr[di] = prov.table_base_sgpr[si];
                prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[si];
                prov.heap_base_kind[di] = prov.heap_base_kind[si];
                prov.loaded_desc_kind[di] = prov.loaded_desc_kind[si];
                prov.loaded_res_kind[di] = prov.loaded_res_kind[si];
                prov.loaded_byte_stride[di] = prov.loaded_byte_stride[si];
                prov.loaded_rsrc_class[di] = prov.loaded_rsrc_class[si];
                prov.is_pc_pool[di] = prov.is_pc_pool[si];
                prov.is_spilled_ptr[di] = prov.is_spilled_ptr[si];
            } else {
                prov.table_base_sgpr[di] = -1;
                prov.loaded_rsrc_idx[di] = -1;
                prov.heap_base_kind[di] = HeapPtrKind::None;
                prov.loaded_desc_kind[di] = HeapPtrKind::None;
                prov.loaded_res_kind[di] = 0u;
                prov.loaded_byte_stride[di] = 0u;
                prov.loaded_rsrc_class[di] = 0u;
                prov.is_pc_pool[di] = false;
                prov.is_spilled_ptr[di] = false;
            }
            return;
        }
        if (ins.mnemonic == "s_mov_b64" && dst_reg >= 0 && dst_reg + 1 < 128) {
            const auto di = static_cast<std::size_t>(dst_reg);
            if (src0_reg >= 0 && src0_reg + 1 < 128) {
                const auto si = static_cast<std::size_t>(src0_reg);
                prov.table_base_sgpr[di] = prov.table_base_sgpr[si];
                prov.table_base_sgpr[di + 1u] = prov.table_base_sgpr[si + 1u];
                prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[si];
                prov.loaded_rsrc_idx[di + 1u] = prov.loaded_rsrc_idx[si + 1u];
                prov.heap_base_kind[di] = prov.heap_base_kind[si];
                prov.heap_base_kind[di + 1u] = prov.heap_base_kind[si + 1u];
                prov.loaded_desc_kind[di] = prov.loaded_desc_kind[si];
                prov.loaded_desc_kind[di + 1u] = prov.loaded_desc_kind[si + 1u];
                prov.loaded_res_kind[di] = prov.loaded_res_kind[si];
                prov.loaded_res_kind[di + 1u] = prov.loaded_res_kind[si + 1u];
                prov.loaded_byte_stride[di] = prov.loaded_byte_stride[si];
                prov.loaded_byte_stride[di + 1u] = prov.loaded_byte_stride[si + 1u];
                prov.loaded_rsrc_class[di] = prov.loaded_rsrc_class[si];
                prov.loaded_rsrc_class[di + 1u] = prov.loaded_rsrc_class[si + 1u];
                prov.is_pc_pool[di] = prov.is_pc_pool[si];
                prov.is_pc_pool[di + 1u] = prov.is_pc_pool[si + 1u];
                prov.is_spilled_ptr[di] = prov.is_spilled_ptr[si];
                prov.is_spilled_ptr[di + 1u] = prov.is_spilled_ptr[si + 1u];
            } else {
                prov.table_base_sgpr[di] = prov.table_base_sgpr[di + 1u] = -1;
                prov.loaded_rsrc_idx[di] = prov.loaded_rsrc_idx[di + 1u] = -1;
                prov.heap_base_kind[di] = prov.heap_base_kind[di + 1u] = HeapPtrKind::None;
                prov.loaded_desc_kind[di] = prov.loaded_desc_kind[di + 1u] = HeapPtrKind::None;
                prov.loaded_res_kind[di] = prov.loaded_res_kind[di + 1u] = 0u;
                prov.loaded_byte_stride[di] = prov.loaded_byte_stride[di + 1u] = 0u;
                prov.loaded_rsrc_class[di] = prov.loaded_rsrc_class[di + 1u] = 0u;
                prov.is_pc_pool[di] = prov.is_pc_pool[di + 1u] = false;
                prov.is_spilled_ptr[di] = prov.is_spilled_ptr[di + 1u] = false;
            }
            return;
        }
    }

    if (ins.encoding == InstEncoding::Sop2 &&
        (ins.mnemonic == "s_add_u32" || ins.mnemonic == "s_addc_u32") && dst_reg >= 0) {
        const auto di = static_cast<std::size_t>(dst_reg);
        const int src1_reg = ScalarRegIndex(ins.src1);
        const bool s0_pc = src0_reg >= 0 && prov.is_pc_pool[static_cast<std::size_t>(src0_reg)];
        const bool s1_pc = src1_reg >= 0 && prov.is_pc_pool[static_cast<std::size_t>(src1_reg)];
        // A directly indexed heap base (no root table; value 0 in the heap-index model) plus a byte
        // offset still addresses that heap. The sum holds bytes; descriptor loads through it divide
        // the whole address by the descriptor size. Loose FSPX programs form most of their
        // descriptor addresses this way (s_add_u32 lo, base, offset; s_addc_u32 hi, 0, 0).
        const auto heap_of = [&](const Rdna2Operand& op) noexcept {
            const int r = ScalarRegIndex(op);
            if (r < 0) return HeapPtrKind::None;
            const auto i = static_cast<std::size_t>(r);
            return prov.table_base_sgpr[i] < 0 ? prov.heap_base_kind[i] : HeapPtrKind::None;
        };
        const auto k0 = heap_of(ins.src0);
        const auto k1 = heap_of(ins.src1);
        const auto heap_sum = (ins.mnemonic == "s_add_u32" && (k0 != HeapPtrKind::None) != (k1 != HeapPtrKind::None))
            ? (k0 != HeapPtrKind::None ? k0 : k1) : HeapPtrKind::None;
        prov.table_base_sgpr[di] = -1;
        prov.loaded_rsrc_idx[di] = -1;
        prov.heap_base_kind[di] = heap_sum;
        prov.loaded_desc_kind[di] = HeapPtrKind::None;
        prov.loaded_res_kind[di] = 0u;
        prov.loaded_byte_stride[di] = 0u;
        prov.loaded_rsrc_class[di] = 0u;
        prov.is_pc_pool[di] = s0_pc || s1_pc;
        prov.is_spilled_ptr[di] = false;
        return;
    }

    if (ins.encoding == InstEncoding::Smem) {
        std::uint32_t dwords = 0u;
        if (ins.opcode == 0u || ins.opcode == 8u) dwords = 1u;
        else if (ins.opcode == 1u || ins.opcode == 9u) dwords = 2u;
        else if (ins.opcode == 2u || ins.opcode == 10u) dwords = 4u;
        else if (ins.opcode == 3u || ins.opcode == 11u) dwords = 8u;
        else if (ins.opcode == 4u || ins.opcode == 12u) dwords = 16u;
        const std::uint32_t sdata = dst_reg >= 0 ? static_cast<std::uint32_t>(dst_reg) : 128u;
        const std::uint32_t sbase = ins.mem_srsrc;
        // The base's provenance before the load replaces it (s_load_dwordx4 s[8:11], s[8:9], ...).
        const HeapPtrKind base_kind = sbase < 128u ? prov.heap_base_kind[sbase] : HeapPtrKind::None;
        const int base_table = sbase < 128u ? prov.table_base_sgpr[sbase] : -1;
        for (std::uint32_t k = 0u; k < dwords && (sdata + k) < 128u; ++k) {
            prov.table_base_sgpr[sdata + k] = -1;
            prov.loaded_rsrc_idx[sdata + k] = -1;
            prov.heap_base_kind[sdata + k] = HeapPtrKind::None;
            prov.loaded_desc_kind[sdata + k] = HeapPtrKind::None;
            prov.loaded_res_kind[sdata + k] = 0u;
            prov.loaded_byte_stride[sdata + k] = 0u;
            prov.loaded_rsrc_class[sdata + k] = 0u;
            prov.is_pc_pool[sdata + k] = false;
            prov.is_spilled_ptr[sdata + k] = false;
        }
        // A descriptor load from a heap or table base: every slot it covers starts one descriptor.
        const auto geo = DescriptorSlotsOfLoad(ins.opcode, base_kind);
        for (std::uint32_t j = 0u; j < geo.slots; ++j) {
            const std::uint32_t d = sdata + j * geo.slot_dwords;
            if (d >= 128u) break;
            prov.loaded_desc_kind[d] = base_kind;
            if (base_table >= 0 && ins.smem_soffset >= 106u) {
                const auto orig_tsgpr = static_cast<std::uint32_t>(base_table);
                const auto* tb = container.root_abi.FindTableBinding(orig_tsgpr, ins.smem_imm_offset / 4u + j * geo.slot_dwords);
                if (tb) {
                    prov.loaded_rsrc_idx[d] = FindDeclResource(decl_resources, tb->rsrc_class, tb->register_space, tb->shader_register);
                    prov.loaded_res_kind[d] = static_cast<std::uint8_t>(tb->psv_res_kind);
                    prov.loaded_byte_stride[d] = static_cast<std::uint16_t>((std::min<std::uint32_t>)(tb->stride_or_dim, 65535u));
                    prov.loaded_rsrc_class[d] = static_cast<std::uint16_t>(tb->rsrc_class);
                }
            }
        }
        return;
    }

    ClearScalarProvenance(prov, ins.dst);
}

struct DropTracker {
    std::uint32_t count = 0u;
    std::string first_reason;
    std::map<std::string, std::uint64_t> mnemonics;
    bool cur_inst_dropped = false;
    // Diagnostics only: s_load through an address no provenance explains (no heap or table base,
    // no root descriptor), translated with the heap-index pointer model.
    std::vector<std::uint32_t> untracked_address_load_pcs;

    void BeginInst() noexcept { cur_inst_dropped = false; }

    void Drop(const Rdna2Instruction& ins, const char* why) {
        if (cur_inst_dropped) return;
        cur_inst_dropped = true;
        ++count;
        const std::string mn = ins.mnemonic.empty() ? std::string("unknown") : ins.mnemonic;
        ++mnemonics[mn];
        if (first_reason.empty()) {
            char buf[192]{};
            std::snprintf(buf, sizeof(buf), "%s [mnemonic=%s enc=%u op=%u w0=0x%08X]",
                          why,
                          ins.mnemonic.empty() ? "unknown" : ins.mnemonic.c_str(),
                          static_cast<unsigned>(ins.encoding),
                          ins.opcode,
                          ins.raw_words[0]);
            first_reason = buf;
        }
    }

    // The program as a whole cannot be emitted faithfully (no single instruction is at fault).
    void Fail(const char* category, const char* why) {
        ++count;
        ++mnemonics[category];
        if (first_reason.empty()) first_reason = why;
    }
};

constexpr const char* kRuntimeHelperSentinel = "// @@xsx-runtime-helpers@@\n";

bool IsHlslIdentChar(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

bool ReferencesIdentifier(std::string_view text, std::string_view name) noexcept {
    if (name.empty()) return false;
    for (std::size_t pos = text.find(name); pos != std::string_view::npos; pos = text.find(name, pos + 1u)) {
        const bool left = pos == 0u || !IsHlslIdentChar(text[pos - 1u]);
        const std::size_t end = pos + name.size();
        const bool right = end >= text.size() || !IsHlslIdentChar(text[end]);
        if (left && right) return true;
    }
    return false;
}

// Name declared by a top-level helper definition: a function, a struct or a groupshared array.
std::string HelperDefinitionName(std::string_view first_line) {
    if (first_line.starts_with("struct ")) {
        std::size_t e = 7u;
        while (e < first_line.size() && IsHlslIdentChar(first_line[e])) ++e;
        return std::string(first_line.substr(7u, e - 7u));
    }
    const std::size_t paren = first_line.find('(');
    const std::size_t bracket = first_line.find('[');
    const std::size_t stop = (std::min)(paren, bracket);
    if (stop == std::string_view::npos || stop == 0u) return {};
    std::size_t s = stop;
    while (s > 0u && IsHlslIdentChar(first_line[s - 1u])) --s;
    return std::string(first_line.substr(s, stop - s));
}

// Keeps the runtime helpers that the program references directly or through other kept
// helpers, in their original order. The HLSL text of a shader therefore changes only when
// a helper it uses changes.
std::string KeepReferencedHelpers(const std::string& helpers, std::string_view program) {
    struct Item {
        std::string text;
        std::string name;
        bool keep = false;
    };
    std::vector<Item> items;
    std::size_t pos = 0u;
    while (pos < helpers.size()) {
        std::size_t eol = helpers.find('\n', pos);
        if (eol == std::string::npos) eol = helpers.size() - 1u;
        const std::string_view line(helpers.data() + pos, eol - pos + 1u);
        if (items.empty() || (!line.empty() && (IsHlslIdentChar(line[0]) && !(line[0] >= '0' && line[0] <= '9')))) {
            items.push_back({});
            items.back().name = HelperDefinitionName(line);
        }
        items.back().text.append(line);
        pos = eol + 1u;
    }
    for (auto& item : items) item.keep = item.name.empty() || ReferencesIdentifier(program, item.name);
    for (bool grew = true; grew;) {
        grew = false;
        for (std::size_t i = 0u; i < items.size(); ++i) {
            if (items[i].keep) continue;
            for (std::size_t k = 0u; k < items.size(); ++k) {
                if (k != i && items[k].keep && ReferencesIdentifier(items[k].text, items[i].name)) {
                    items[i].keep = true;
                    grew = true;
                    break;
                }
            }
        }
    }
    std::string kept;
    kept.reserve(helpers.size());
    for (const auto& item : items) {
        if (item.keep) kept += item.text;
    }
    return kept;
}

// Emitted HLSL that synchronizes the thread group (directly or through a wave64 bridge helper).
bool HlslTextHasGroupSync(const std::string& text) noexcept {
    return text.find("GroupMemoryBarrierWithGroupSync") != std::string::npos ||
           text.find("AllMemoryBarrierWithGroupSync") != std::string::npos ||
           text.find("W64_Ballot(") != std::string::npos || text.find("W64_ReadLaneUniform(") != std::string::npos ||
           text.find("W64_GroupVote(") != std::string::npos || text.find("W64_Bpermute(") != std::string::npos;
}

// PKT-42 (DEC-222): one emitted line `vX = (COND) ? (RHS) : vX;` (a VALU result written only for active lanes) as
// `vX = (RHS);` for a run that sits under one `if (COND)`. Lane-crossing, derivative, memory and mask operations stay
// out: inside a per-lane branch they would see other participants or other masks. Anything else is left unchanged.
bool UngatePredicatedVgprLine(const std::string& line, const std::string& cond, std::string& out) {
    const auto eq = line.find(" = (");
    if (eq == std::string::npos || eq < 2u || line[0] != 'v') return false;
    for (std::size_t i = 1; i < eq; ++i)
        if (line[i] < '0' || line[i] > '9') return false;
    const std::string vname = line.substr(0, eq);
    const std::string prefix = vname + " = (" + cond + ") ? (";
    const std::string suffix = ") : " + vname + ";";
    if (line.size() <= prefix.size() + suffix.size() || line.compare(0, prefix.size(), prefix) != 0 ||
        line.compare(line.size() - suffix.size(), suffix.size(), suffix) != 0)
        return false;
    const std::string rhs = line.substr(prefix.size(), line.size() - prefix.size() - suffix.size());
    static const char* const kForbidden[] = {"exec_", "vcc", "scc", "Wave", "Quad", "ddx", "ddy", "Sample", "Gather",
                                             "Interlocked", "W64_", "_w64", "Barrier", "Rdna2_Dpp", "Rdna2_PermLane",
                                             "Rdna2_NetReport", "ResourceDescriptorHeap", "_lds", ".Load", ".Store", "{",
                                             "}", ";", "m0", "_tgt"};
    for (const char* f : kForbidden)
        if (rhs.find(f) != std::string::npos) return false;
    // PKT-42 follow-up (AUD-42 A42-03, Hydrogen/Codex review): a helper's name says nothing about its body
    // (Rdna2_DsSwizzle32 reads other lanes via WaveReadLaneAt). Only helpers checked to be pure and lane-local may
    // run inside a run; every other Rdna2_ call, including helpers added later, ends the run.
    static const char* const kLaneLocalHelpers[] = {
        "Rdna2_BfeI32",      "Rdna2_BfeU32",       "Rdna2_BitReplicate16", "Rdna2_ClampColorExport", "Rdna2_CubeDir",
        "Rdna2_CubeId",      "Rdna2_CubeMa",       "Rdna2_CubeSc",         "Rdna2_CubeTc",           "Rdna2_Dot4I8",
        "Rdna2_ExtractSdwa", "Rdna2_F32ToF16",     "Rdna2_F32ToF16Rm",     "Rdna2_FloatClass32",     "Rdna2_LdexpF32",
        "Rdna2_MergeSdwa",   "Rdna2_OmodClamp",    "Rdna2_PermB32",        "Rdna2_PermOneByte",      "Rdna2_SignExt6"};
    for (std::size_t p = rhs.find("Rdna2_"); p != std::string::npos; p = rhs.find("Rdna2_", p + 1u)) {
        std::size_t e = p;
        while (e < rhs.size() && (std::isalnum(static_cast<unsigned char>(rhs[e])) != 0 || rhs[e] == '_')) ++e;
        const std::string name = rhs.substr(p, e - p);
        bool allowed = false;
        for (const char* h : kLaneLocalHelpers)
            if (name == h) allowed = true;
        if (!allowed) return false;
    }
    out = vname + " = (" + rhs + ");";
    return true;
}

struct EmitCtx {
    ShaderStage stage = ShaderStage::Compute;
    std::uint32_t max_s = 16u;
    std::uint32_t max_v = 16u;
    std::uint32_t lds_dwords = 1024u;
    std::uint32_t max_sm_minor = 6u;
    bool is_wave32 = false;
    bool is_class_c = false;
    bool is_multi_vw64_sync = false;
    bool exec_is_const_all = false;
    bool inject_lds_raw_barriers = false;
    bool split_wave_single_half = false; // wave64 program whose group fits into one wave32 half
    bool has_any_barrier = false;
    // PKT-33 (RA P1-11): EXEC/VCC branches are decided for the whole guest wave (host wave = guest wave).
    bool wave_uniform_branches = false;
    // AUD-42 A42-05: per SALU pc, which operands hold a wave mask (LaneMaskOperandsByPc).
    const std::vector<std::uint8_t>* lane_mask_ops = nullptr;
    // AUD-42 A42-07 (Hydrogen review 3, Q4): false while the SCC the current instruction writes is overwritten before
    // any read; its wave-wide form (a ballot) is then not needed.
    bool scc_live = true;
    const std::vector<std::uint8_t>* scc_live_out = nullptr; // per SSA block id: SCC read after the block
    // PKT-33 (RA P1-11): the branches the whole thread group decides in a split wave64 program (see EmitHlslFromSsa).
    std::vector<const StructuredStmt*> group_vote_ifs;
    bool writes_global_memory = false;
    bool uses_lds = false;
    bool has_code_pool = false;
    std::uint32_t code_pool_base_dw = 0u;
    std::uint32_t code_pool_count = 0u;

    bool has_uav_u0 = false;
    bool has_srv_t0 = false;
    bool has_fssm_va_dir = false;
    bool has_spilled_user_data = false;
    std::string default_tex_name;
    std::uint32_t default_tex_kind = 2u;
    std::string samp_name;
    std::string cmp_samp_name;

    const ParsedShaderContainer* container = nullptr;
    const std::vector<DeclResourceInfo>* decl_resources = nullptr;
    const std::vector<SignatureElement>* inputs = nullptr;
    const std::vector<SignatureElement>* outputs = nullptr;
    std::vector<std::uint32_t> ps_attr_regs;
    std::vector<std::uint32_t> vs_param_regs;
};

std::string SgprName(std::uint32_t idx, std::uint32_t max_s) {
    if (idx == 106u) return "vcc_lo";
    if (idx == 107u) return "vcc_hi";
    if (idx == 124u) return "0u";
    if (idx == 126u) return "exec_lo";
    if (idx == 127u) return "exec_hi";
    if (idx < max_s) return "s" + std::to_string(idx);
    return "0u";
}

std::string VgprName(std::uint32_t idx, std::uint32_t max_v) {
    if (idx < max_v) return "v" + std::to_string(idx);
    return "v0";
}

std::string EmitLaneActiveExpr(const EmitCtx& ctx) {
    if (ctx.is_multi_vw64_sync) {
        return "(_w64_act && W64_LaneActive(exec_lo, exec_hi, _w64.vlane))";
    }
    if (ctx.is_class_c) {
        return "W64_LaneActive(exec_lo, exec_hi, _w64.vlane)";
    }
    return ctx.is_wave32 ? "exec_lo != 0u" : "(exec_lo | exec_hi) != 0u";
}

std::string EmitOperandAsU32(const EmitCtx& ctx,
                             const Rdna2Instruction& ins,
                             const Rdna2Operand& op,
                             DropTracker& dt) {
    char buf[64]{};
    switch (op.kind) {
        case OperandKind::Sgpr: {
            if (op.reg_index < 0 ||
                (static_cast<std::uint32_t>(op.reg_index) >= ctx.max_s && op.reg_index != 106 && op.reg_index != 107)) {
                dt.Drop(ins, "SGPR source out of range");
                return "0u";
            }
            return SgprName(static_cast<std::uint32_t>(op.reg_index), ctx.max_s);
        }
        case OperandKind::Vgpr: {
            if (op.reg_index < 0 || static_cast<std::uint32_t>(op.reg_index) >= ctx.max_v) {
                dt.Drop(ins, "VGPR source out of range");
                return "0u";
            }
            return VgprName(static_cast<std::uint32_t>(op.reg_index), ctx.max_v);
        }
        case OperandKind::InlineInt:
            std::snprintf(buf, sizeof(buf), "0x%08Xu", static_cast<std::uint32_t>(op.reg_index));
            return buf;
        case OperandKind::InlineFloatBits:
        case OperandKind::Literal32:
            std::snprintf(buf, sizeof(buf), "0x%08Xu", op.literal_u32);
            return buf;
        case OperandKind::SpecialVccLo: return "vcc_lo";
        case OperandKind::SpecialVccHi: return "vcc_hi";
        case OperandKind::SpecialExecLo: return "exec_lo";
        case OperandKind::SpecialExecHi: return "exec_hi";
        case OperandKind::SpecialScc: return "scc";
        case OperandKind::SpecialM0: return "m0";
        case OperandKind::SpecialNull: return "0u";
        default: return "0u";
    }
}

std::string ApplyFloatBitModsExpr(const std::string& raw_u32, const Rdna2Operand& op) {
    std::string e = raw_u32;
    if (op.abs) e = "((" + e + ") & 0x7FFFFFFFu)";
    if (op.neg) e = "((" + e + ") ^ 0x80000000u)";
    return e;
}

std::string EmitPairElemU32(const EmitCtx& ctx,
                            const Rdna2Instruction& ins,
                            const Rdna2Operand& op,
                            int hi,
                            DropTracker& dt) {
    if (op.kind == OperandKind::Sgpr && op.reg_index >= 0) {
        const auto idx = static_cast<std::uint32_t>(op.reg_index + hi);
        if (idx == 106u) return "vcc_lo";
        if (idx == 107u) return "vcc_hi";
        if (idx >= ctx.max_s) {
            dt.Drop(ins, "SGPR 64-bit source out of range");
            return "0u";
        }
        return SgprName(idx, ctx.max_s);
    }
    if (op.kind == OperandKind::Vgpr && op.reg_index >= 0) {
        const auto idx = static_cast<std::uint32_t>(op.reg_index + hi);
        if (idx >= ctx.max_v) {
            dt.Drop(ins, "VGPR 64-bit source out of range");
            return "0u";
        }
        return VgprName(idx, ctx.max_v);
    }
    if (op.kind == OperandKind::SpecialExecLo || op.kind == OperandKind::SpecialExecHi) {
        return hi ? "exec_hi" : "exec_lo";
    }
    if (op.kind == OperandKind::SpecialVccLo || op.kind == OperandKind::SpecialVccHi) {
        return hi ? "vcc_hi" : "vcc_lo";
    }
    if (op.kind == OperandKind::InlineInt) {
        const auto sext64 = static_cast<std::uint64_t>(static_cast<std::int64_t>(op.reg_index));
        const auto part = static_cast<std::uint32_t>(hi ? (sext64 >> 32) : (sext64 & 0xFFFFFFFFULL));
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%08Xu", part);
        return buf;
    }
    if (op.kind == OperandKind::SpecialNull) {
        return "0u";
    }
    return hi ? "0u" : EmitOperandAsU32(ctx, ins, op, dt);
}

std::string EmitF64Expr(const EmitCtx& ctx,
                        const Rdna2Instruction& ins,
                        const Rdna2Operand& op,
                        DropTracker& dt) {
    std::string lo = "0u";
    std::string hi = "0u";
    if ((op.kind == OperandKind::Vgpr || op.kind == OperandKind::Sgpr) && op.reg_index >= 0) {
        lo = EmitPairElemU32(ctx, ins, op, 0, dt);
        hi = EmitPairElemU32(ctx, ins, op, 1, dt);
    } else if (op.kind == OperandKind::InlineInt) {
        const double dv = static_cast<double>(op.reg_index);
        std::uint64_t bits = 0ULL;
        std::memcpy(&bits, &dv, sizeof(bits));
        char b0[24]{}, b1[24]{};
        std::snprintf(b0, sizeof(b0), "0x%08Xu", static_cast<std::uint32_t>(bits));
        std::snprintf(b1, sizeof(b1), "0x%08Xu", static_cast<std::uint32_t>(bits >> 32));
        lo = b0;
        hi = b1;
    } else if (op.kind == OperandKind::InlineFloatBits) {
        std::uint64_t bits = 0ULL;
        if (op.literal_u32 == 0x3E22F983u) {
            bits = 0x3FC45F306DC9C882ULL; // RDNA2 1/(2*pi) in binary64
        } else {
            float fv = 0.0f;
            std::memcpy(&fv, &op.literal_u32, sizeof(fv));
            const double dv = static_cast<double>(fv);
            std::memcpy(&bits, &dv, sizeof(bits));
        }
        char b0[24]{}, b1[24]{};
        std::snprintf(b0, sizeof(b0), "0x%08Xu", static_cast<std::uint32_t>(bits));
        std::snprintf(b1, sizeof(b1), "0x%08Xu", static_cast<std::uint32_t>(bits >> 32));
        lo = b0;
        hi = b1;
    } else if (op.kind == OperandKind::Literal32) {
        // GFX10 places 32-bit literals in the high 32 bits of an F64 operand.
        char b1[24]{};
        std::snprintf(b1, sizeof(b1), "0x%08Xu", op.literal_u32);
        lo = "0u";
        hi = b1;
    } else if (op.kind != OperandKind::SpecialNull) {
        dt.Drop(ins, "64-bit float source unsupported");
    }
    if (op.abs) hi = "((" + hi + ") & 0x7FFFFFFFu)";
    if (op.neg) hi = "((" + hi + ") ^ 0x80000000u)";
    return "asdouble(" + lo + ", " + hi + ")";
}

std::string EmitHalfPreserveMerge(const EmitCtx& ctx,
                                  const Rdna2Instruction& ins,
                                  const std::string& val16_expr,
                                  bool is_vop3) {
    if (ins.sub_encoding == InstSubEncoding::Sdwa || ins.dst.kind != OperandKind::Vgpr || ins.dst.reg_index < 0) {
        return "(" + val16_expr + ") & 0xFFFFu";
    }
    const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
    if (is_vop3 && (ins.vop3_opsel & 8u) != 0u) {
        return "(" + dv + " & 0xFFFFu) | (((" + val16_expr + ") & 0xFFFFu) << 16)";
    }
    return "(" + dv + " & 0xFFFF0000u) | ((" + val16_expr + ") & 0xFFFFu)";
}

std::string EmitScalarAssignU32(const EmitCtx& ctx,
                                const Rdna2Instruction& ins,
                                const Rdna2Operand& dst,
                                const std::string& rhs_u32,
                                DropTracker& dt) {
    if (dst.kind == OperandKind::SpecialNull) return "";
    if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0) {
        const auto idx = static_cast<std::uint32_t>(dst.reg_index);
        if (idx == 106u) return "vcc_lo = (" + rhs_u32 + ");";
        if (idx == 107u) return "vcc_hi = (" + rhs_u32 + ");";
        if (idx < ctx.max_s) return SgprName(idx, ctx.max_s) + " = (" + rhs_u32 + ");";
    }
    if (dst.kind == OperandKind::SpecialVccLo) return "vcc_lo = (" + rhs_u32 + ");";
    if (dst.kind == OperandKind::SpecialVccHi) return "vcc_hi = (" + rhs_u32 + ");";
    if (dst.kind == OperandKind::SpecialExecLo) return "exec_lo = (" + rhs_u32 + ");";
    if (dst.kind == OperandKind::SpecialExecHi) return "exec_hi = (" + rhs_u32 + ");";
    if (dst.kind == OperandKind::SpecialScc) return "scc = (" + rhs_u32 + ");";
    if (dst.kind == OperandKind::SpecialM0) return "m0 = (" + rhs_u32 + ");";
    dt.Drop(ins, "Scalar destination out of range");
    return "";
}

std::string EmitPairAssignU32(const EmitCtx& ctx,
                              const Rdna2Instruction& ins,
                              const Rdna2Operand& dst,
                              const std::string& lo_expr,
                              const std::string& hi_expr,
                              DropTracker& dt) {
    if (dst.kind == OperandKind::SpecialNull) return "";
    if (dst.kind == OperandKind::Sgpr && dst.reg_index >= 0) {
        const auto i0 = static_cast<std::uint32_t>(dst.reg_index);
        const auto i1 = i0 + 1u;
        const bool ok0 = (i0 < ctx.max_s || i0 == 106u || i0 == 107u);
        const bool ok1 = (i1 < ctx.max_s || i1 == 106u || i1 == 107u);
        if (ok0 && ok1) {
            return "{ uint _plo = (" + lo_expr + "); uint _phi = (" + hi_expr + "); " +
                   SgprName(i0, ctx.max_s) + " = _plo; " + SgprName(i1, ctx.max_s) + " = _phi; }";
        }
    }
    if (dst.kind == OperandKind::SpecialExecLo) {
        return "{ uint _plo = (" + lo_expr + "); uint _phi = (" + hi_expr + "); exec_lo = _plo; exec_hi = _phi; }";
    }
    if (dst.kind == OperandKind::SpecialVccLo) {
        return "{ uint _plo = (" + lo_expr + "); uint _phi = (" + hi_expr + "); vcc_lo = _plo; vcc_hi = _phi; }";
    }
    dt.Drop(ins, "64-bit destination register out of range");
    return "";
}

std::string EmitPredicatedValuAssignU32(const EmitCtx& ctx,
                                        const Rdna2Instruction& ins,
                                        const Rdna2Operand& dst,
                                        const std::string& rhs_u32,
                                        DropTracker& dt,
                                        const std::string& extra_cond = std::string()) {
    if (dst.kind == OperandKind::Vgpr && dst.reg_index >= 0 &&
        static_cast<std::uint32_t>(dst.reg_index) < ctx.max_v) {
        const std::string vname = VgprName(static_cast<std::uint32_t>(dst.reg_index), ctx.max_v);
        std::string rhs = rhs_u32;
        if (ins.sub_encoding == InstSubEncoding::Sdwa) {
            rhs = "Rdna2_MergeSdwa(" + vname + ", (" + rhs + "), " +
                  std::to_string(ins.sdwa_dst_sel & 7u) + "u, " +
                  std::to_string(ins.sdwa_dst_unused & 3u) + "u)";
        }
        if (ctx.exec_is_const_all && extra_cond.empty()) {
            return vname + " = (" + rhs + ");";
        }
        std::string cond = EmitLaneActiveExpr(ctx);
        if (!extra_cond.empty()) cond = ctx.exec_is_const_all ? extra_cond : ("(" + cond + ") && " + extra_cond);
        return vname + " = (" + cond + ") ? (" + rhs + ") : " + vname + ";";
    }
    return EmitScalarAssignU32(ctx, ins, dst, rhs_u32, dt);
}

// AUD-42 A42-04 (Hydrogen review): outside the wave64 bridge EXEC and VCC hold one boolean per lane, so a SALU result
// on them is the lane's own bit. The guest's SCC belongs to the wave ("any lane" for a value, "every lane" for an
// equality). Where the guest wave decides every EXEC/VCC branch (wave_uniform_branches) all lanes reach the
// instruction and the wave answers; elsewhere the lane's bit stays (as before).
bool IsLaneMaskOperand(const Rdna2Operand& o) noexcept {
    return o.kind == OperandKind::SpecialExecLo || o.kind == OperandKind::SpecialExecHi ||
           o.kind == OperandKind::SpecialVccLo || o.kind == OperandKind::SpecialVccHi;
}
// AUD-42 A42-05 (Hydrogen review): masks are also copied into SGPRs (s_mov s4, exec_lo; s_and_b32 s2, s1, exec_lo;
// v_cmp results) and compared there; the analysis of the program says which operands hold one.
// AUD-42 A42-07: with the data-flow analysis (wave-uniform programs) its bits decide alone: VCC is a mask only where a
// compare wrote it (compilers also keep scalars in vcc_lo/vcc_hi). Without it, EXEC and VCC count as masks.
std::uint8_t LaneMaskBits(const EmitCtx& ctx, const Rdna2Instruction& ins) noexcept {
    if (ctx.lane_mask_ops && !ctx.lane_mask_ops->empty())
        return ins.pc_dword < ctx.lane_mask_ops->size() ? (*ctx.lane_mask_ops)[ins.pc_dword] : std::uint8_t{0};
    return static_cast<std::uint8_t>((IsLaneMaskOperand(ins.src0) ? kMaskSrc0 : 0u) |
                                     (IsLaneMaskOperand(ins.src1) ? kMaskSrc1 : 0u));
}
bool IsExecOperand(const Rdna2Operand& o) noexcept {
    return o.kind == OperandKind::SpecialExecLo || o.kind == OperandKind::SpecialExecHi;
}
// For SCC "any lane" (non-destructive for a scalar: the same in every lane) direct VCC operands still count.
bool TouchesLaneMask(const EmitCtx& ctx, const Rdna2Instruction& ins) noexcept {
    return LaneMaskBits(ctx, ins) != 0u || IsLaneMaskOperand(ins.dst) || IsLaneMaskOperand(ins.src0) ||
           IsLaneMaskOperand(ins.src1);
}
// A mask operand as the guest's bit mask where the guest wave decides branches (all lanes reach the instruction).
// AUD-42 A42-06/A42-07 (Hydrogen reviews 3/4): only EXEC is a mask for certain; VCC and SGPRs "may be a mask" where
// paths with and without one meet, so Rdna2_MaskOrScalar keeps a scalar (same in every lane) unchanged. hi_half: the
// upper word of a 64-bit operand; in a wave64 program of at most 32 threads guest lanes 32..63 do not exist.
std::string GuestMaskOperand(const EmitCtx& ctx, const Rdna2Instruction& ins, std::uint8_t bit, const std::string& expr,
                             bool hi_half = false) {
    if (!ctx.wave_uniform_branches || (LaneMaskBits(ctx, ins) & bit) == 0u) return expr;
    const Rdna2Operand& op = bit == kMaskSrc0 ? ins.src0 : (bit == kMaskSrc1 ? ins.src1 : ins.dst);
    if (IsExecOperand(op)) {
        if (hi_half && !ctx.is_wave32) return "0u";
        return "Rdna2_GuestMask((" + expr + ") != 0u)";
    }
    if (hi_half && !ctx.is_wave32) return expr;
    return "Rdna2_MaskOrScalar(" + expr + ")";
}
// AUD-42 A42-07: SCC liveness. Reads: s_cselect, s_cmovk, s_addc/s_subb, an SCC operand, s_cbranch_scc0/1 (and the
// block's SCC branch condition). Writes: only instructions whose translation assigns scc unconditionally (checked
// in EmitInstructionHlsl); an instruction missing here keeps SCC live, which is the safe side.
bool InstReadsScc(const Rdna2Instruction& ins) noexcept {
    if (ins.src0.kind == OperandKind::SpecialScc || ins.src1.kind == OperandKind::SpecialScc ||
        ins.src2.kind == OperandKind::SpecialScc)
        return true;
    if (ins.encoding == InstEncoding::Sopp) return ins.opcode == 4u || ins.opcode == 5u;
    const auto& m = ins.mnemonic;
    return m == "s_cselect_b32" || m == "s_cselect_b64" || m.starts_with("s_cmov") || m == "s_addc_u32" ||
           m == "s_subb_u32";
}
bool InstWritesScc(const Rdna2Instruction& ins) noexcept {
    const auto& m = ins.mnemonic;
    if (ins.encoding == InstEncoding::Sopc) return true;
    if (m.starts_with("s_cmpk_") || m == "s_addk_i32") return true;
    if (m.find("saveexec") != std::string::npos || m.find("wrexec") != std::string::npos) return true;
    static const char* const kWrites[] = {
        "s_not_b32", "s_not_b64", "s_wqm_b32", "s_wqm_b64", "s_bcnt1_i32_b32", "s_bcnt1_i32_b64", "s_abs_i32",
        "s_add_u32", "s_sub_u32", "s_add_i32", "s_sub_i32", "s_addc_u32", "s_subb_u32", "s_min_i32", "s_min_u32",
        "s_max_i32", "s_max_u32", "s_absdiff_i32", "s_and_b32", "s_or_b32", "s_xor_b32", "s_andn2_b32", "s_orn2_b32",
        "s_nand_b32", "s_nor_b32", "s_xnor_b32", "s_lshl_b32", "s_lshr_b32", "s_ashr_i32", "s_and_b64", "s_or_b64",
        "s_xor_b64", "s_andn2_b64", "s_orn2_b64", "s_nand_b64", "s_nor_b64", "s_xnor_b64", "s_lshl_b64", "s_lshr_b64"};
    for (const char* w : kWrites)
        if (m == w) return true;
    return false;
}
// SCC for "the result is not zero": lane_nonzero is the lane's condition.
std::string MaskAwareSccAny(const EmitCtx& ctx, bool mask_op, const std::string& lane_nonzero) {
    if (!ctx.scc_live) return "((" + lane_nonzero + ") ? 1u : 0u)"; // A42-07: overwritten before any read
    if (mask_op && ctx.wave_uniform_branches) return "(Rdna2_GuestWaveAny(" + lane_nonzero + ") ? 1u : 0u)";
    return "((" + lane_nonzero + ") ? 1u : 0u)";
}

std::string EmitPredicatedValuAssignF32(const EmitCtx& ctx,
                                        const Rdna2Instruction& ins,
                                        const std::string& rhs_f32,
                                        DropTracker& dt,
                                        const std::string& extra_cond = std::string()) {
    std::string fexpr = rhs_f32;
    if (ins.omod != 0u || ins.clamp != 0u) {
        fexpr = "Rdna2_OmodClamp((" + fexpr + "), " + std::to_string(ins.omod) + "u, " +
                (ins.clamp ? "true" : "false") + ")";
    }
    return EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(" + fexpr + ")", dt, extra_cond);
}

bool EmitHalfInterpolation(std::ostringstream& os, const EmitCtx& ctx, const Rdna2Instruction& ins,
                           const std::string& coordinate, const std::string& s2, DropTracker& dt) {
    if (ctx.stage != ShaderStage::Pixel || !ctx.inputs) return false;
    const auto reg = (ins.vintrp_attr < ctx.ps_attr_regs.size())
                         ? ctx.ps_attr_regs[ins.vintrp_attr]
                         : ins.vintrp_attr;
    auto input = std::find_if(ctx.inputs->begin(), ctx.inputs->end(), [reg](const SignatureElement& e) {
        return e.system_value == 0u && e.register_index == reg && e.packed_half_varying;
    });
    if (input == ctx.inputs->end() && !ins.vintrp_high) {
        input = std::find_if(ctx.inputs->begin(), ctx.inputs->end(), [&](const SignatureElement& e) {
            return e.system_value == 0u && e.register_index == reg &&
                   ((e.NativeMask() & (1u << (ins.vintrp_chan & 3u))) != 0u);
        });
    }
    if (input == ctx.inputs->end()) return false;
    const std::uint8_t nmask = input->NativeMask();
    const int ch = MaskChannelCount(nmask);
    const int local_c = PopCountMaskBefore(nmask, static_cast<int>(ins.vintrp_chan & 3u));
    if (local_c >= ch) return false;
    const std::string base_in = "input.in" + std::to_string(input - ctx.inputs->begin());
    const std::string component = (ch == 1) ? base_in : (base_in + "." + "xyzw"[local_c]);
    const std::string shift = ins.vintrp_high ? " >> 16" : " & 65535u";
    const auto vertex = [&](unsigned i) -> std::string {
        const std::string gav = "GetAttributeAtVertex(" + component + ", " + std::to_string(i) + "u)";
        if (input->packed_half_varying) {
            return "f16tof32(asuint(" + gav + ")" + shift + ")";
        }
        return (input->NativeType() == 1u || input->NativeType() == 2u)
                   ? ("f16tof32(uint(" + gav + ") & 65535u)")
                   : ("float(" + gav + ")");
    };
    const bool final = ins.opcode == 858u;
    // LDS holds P0, P10=(P1-P0) and P20=(P2-P0) as binary16 coefficients.
    const std::string delta = "f16tof32(f32tof16(" + vertex(final ? 2 : 1) + " - " + vertex(0) + "))";
    std::string addend;
    if (ins.opcode == 834u) {
        addend = vertex(0);
    } else if (final) {
        addend = "asfloat(" + ApplyFloatBitModsExpr(s2, ins.src2) + ")";
    } else {
        addend = "f16tof32((" + s2 + ")" + shift + ")";
        if (ins.src2.abs) addend = "abs(" + addend + ")";
        if (ins.src2.neg) addend = "-(" + addend + ")";
    }
    std::string value = "mad(" + delta + ", " + coordinate + ", " + addend + ")";
    if (final) {
        if (ins.omod != 0u || ins.clamp != 0u) {
            value = "Rdna2_OmodClamp((" + value + "), " + std::to_string(ins.omod) + "u, " +
                    (ins.clamp ? "true" : "false") + ")";
        }
        const std::string old = VgprName(static_cast<UINT>(ins.dst.reg_index), ctx.max_v);
        const std::string half = "Rdna2_F32ToF16(" + value + ")";
        const auto merged = (ins.vop3_opsel & 8u) ? "(" + old + " & 65535u) | (" + half + " << 16)"
                                                  : "(" + old + " & 0xffff0000u) | " + half;
        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, merged, dt) << "\n";
    } else {
        os << EmitPredicatedValuAssignF32(ctx, ins, value, dt) << "\n";
    }
    return true;
}

std::string FormatVopcCondition(std::uint32_t op,
                                bool is_16bit,
                                const std::string& s0f,
                                const std::string& s1f,
                                const std::string& s0u,
                                const std::string& s1u) {
    const std::uint32_t low = op & 0x3Fu;
    if (op < 0x80u || (is_16bit && (low >= 0x28u && low <= 0x2Fu)) || (is_16bit && (low >= 0x38u && low <= 0x3Fu))) {
        const std::uint32_t fc = (is_16bit && low >= 0x38u) ? (8u + (low & 7u)) : (low & 0xFu);
        const std::string unord = "(isnan(" + s0f + ") || isnan(" + s1f + "))";
        switch (fc) {
            case 0x0: return "false";
            case 0x1: return "(" + s0f + " < " + s1f + ")";
            case 0x2: return "(" + s0f + " == " + s1f + ")";
            case 0x3: return "(" + s0f + " <= " + s1f + ")";
            case 0x4: return "(" + s0f + " > " + s1f + ")";
            case 0x5: return "(" + s0f + " != " + s1f + " && !" + unord + ")";
            case 0x6: return "(" + s0f + " >= " + s1f + ")";
            case 0x7: return "(!" + unord + ")";
            case 0x8: return unord;
            case 0x9: return "(" + unord + " || !(" + s0f + " >= " + s1f + "))";
            case 0xA: return "(" + unord + " || (" + s0f + " == " + s1f + "))";
            case 0xB: return "(" + unord + " || !(" + s0f + " > " + s1f + "))";
            case 0xC: return "(" + unord + " || !(" + s0f + " <= " + s1f + "))";
            case 0xD: return "(" + unord + " || (" + s0f + " != " + s1f + "))";
            case 0xE: return "(" + unord + " || !(" + s0f + " < " + s1f + "))";
            case 0xF: return "true";
            default: return "false";
        }
    }
    const bool is_unsigned = ((op & 0x40u) != 0u);
    const std::string a_i = is_16bit ? ("(asint((" + s0u + ") << 16) >> 16)") : ("asint(" + s0u + ")");
    const std::string b_i = is_16bit ? ("(asint((" + s1u + ") << 16) >> 16)") : ("asint(" + s1u + ")");
    const std::string a_u = is_16bit ? ("((" + s0u + ") & 0xFFFFu)") : s0u;
    const std::string b_u = is_16bit ? ("((" + s1u + ") & 0xFFFFu)") : s1u;
    switch (op & 0x7u) {
        case 0: return "false";
        case 1: return is_unsigned ? ("(" + a_u + " < " + b_u + ")") : ("(" + a_i + " < " + b_i + ")");
        case 2: return "(" + a_u + " == " + b_u + ")";
        case 3: return is_unsigned ? ("(" + a_u + " <= " + b_u + ")") : ("(" + a_i + " <= " + b_i + ")");
        case 4: return is_unsigned ? ("(" + a_u + " > " + b_u + ")") : ("(" + a_i + " > " + b_i + ")");
        case 5: return "(" + a_u + " != " + b_u + ")";
        case 6: return is_unsigned ? ("(" + a_u + " >= " + b_u + ")") : ("(" + a_i + " >= " + b_i + ")");
        default: return "true";
    }
}

std::string MimgAddrReg(const EmitCtx& ctx, const Rdna2Instruction& ins, std::uint32_t idx) {
    std::uint32_t r = 0u;
    if (ins.mimg_nsa != 0u && idx < 13u) r = ins.mimg_vaddrs[idx];
    else r = ins.mem_vaddr + idx;
    return VgprName((r < ctx.max_v) ? r : 0u, ctx.max_v);
}

void EmitMimgResultCommit(std::ostringstream& os,
                          const EmitCtx& ctx,
                          const Rdna2Instruction& ins,
                          const std::string& vec4_name,
                          bool force_4_chans = false) {
    static const char* const kComp[4] = {"x", "y", "z", "w"};
    const std::uint8_t dm = force_4_chans ? 0xFu : (ins.mimg_dmask ? ins.mimg_dmask : 0xFu);
    const std::uint32_t vd = (ins.mem_vdata < ctx.max_v) ? ins.mem_vdata : 0u;
    os << " bool _mact = (" << EmitLaneActiveExpr(ctx) << ");";
    if (ins.mimg_d16) {
        std::vector<int> chans;
        for (int c = 0; c < 4; ++c) {
            if (dm & (1u << c)) chans.push_back(c);
        }
        std::uint32_t slot = vd;
        for (std::size_t i = 0; i < chans.size(); i += 2u) {
            const std::string lo = "(f32tof16(" + vec4_name + "." + kComp[chans[i]] + ") & 0xFFFFu)";
            const std::string hi = (i + 1u < chans.size())
                                       ? ("((f32tof16(" + vec4_name + "." + kComp[chans[i + 1u]] + ") & 0xFFFFu) << 16)")
                                       : "0u";
            if (slot < ctx.max_v) {
                const std::string vn = VgprName(slot++, ctx.max_v);
                os << " " << vn << " = _mact ? (" << lo << " | " << hi << ") : " << vn << ";";
            }
        }
    } else {
        std::uint32_t slot = vd;
        for (int c = 0; c < 4; ++c) {
            if ((dm & (1u << c)) != 0u && slot < ctx.max_v) {
                const std::string vn = VgprName(slot++, ctx.max_v);
                os << " " << vn << " = _mact ? asuint(" << vec4_name << "." << kComp[c] << ") : " << vn << ";";
            }
        }
    }
}

bool IsMimgCmpMnemonic(const std::string& mn) noexcept {
    std::size_t pos = mn.find('_', 6u);
    while (pos != std::string::npos) {
        const std::size_t next = mn.find('_', pos + 1u);
        const std::string tok = mn.substr(pos + 1u, (next == std::string::npos) ? std::string::npos : (next - pos - 1u));
        if (tok == "c") return true;
        pos = next;
    }
    return false;
}

const char* UnsignedAtomicIntrinsic(std::string_view op) noexcept {
    if (op == "add") return "InterlockedAdd";
    if (op == "umin") return "InterlockedMin";
    if (op == "umax") return "InterlockedMax";
    if (op == "and") return "InterlockedAnd";
    if (op == "or") return "InterlockedOr";
    if (op == "xor") return "InterlockedXor";
    if (op == "swap") return "InterlockedExchange";
    return nullptr;
}

const char* UnsignedImageAtomic(std::string_view mnemonic) noexcept {
    constexpr std::string_view prefix = "image_atomic_";
    if (mnemonic == "image_atomic_cmpswap") return "InterlockedCompareExchange";
    return mnemonic.starts_with(prefix) ? UnsignedAtomicIntrinsic(mnemonic.substr(prefix.size())) : nullptr;
}

const char* IntegerAtomicIntrinsic(std::string_view op) noexcept {
    if (op == "smin") return "InterlockedMin";
    if (op == "smax") return "InterlockedMax";
    if (op == "sub") return "InterlockedAdd";
    if (op == "cmpswap") return "InterlockedCompareExchange";
    return UnsignedAtomicIntrinsic(op);
}

// PKT-33 (RA N-01): head of a compare-exchange retry loop under the reporting safety net (shader/net_report.h).
// Each failed exchange observes a newer value, so the loop ends after at most as many retries as there are competing
// writers; the cap only protects the host GPU from a timeout, and reaching it writes a record (the run is not valid).
// Before, three loops stopped silently after 65,536 retries and two had no bound.
std::string NetCasLoopHead(std::uint32_t site_pc, NetSiteKind kind, bool uav_condition) {
    return std::string(uav_condition ? "[allow_uav_condition] " : "") + "[loop] for (uint _it = 0u;; ++_it) { if (_it >= " +
           std::to_string(kNetLoopCap) + "u) { Rdna2_NetReport(" + std::to_string(site_pc) + "u, " +
           std::to_string(static_cast<std::uint32_t>(kind)) + "u, _it); break; } ";
}

bool EmitVaDirAccess(std::ostringstream& os,
                     const EmitCtx& ctx,
                     const Rdna2Instruction& ins,
                     const std::string& gva_expr,
                     bool load_ok,
                     bool store_ok,
                     bool atomic_ok,
                     std::string_view atomic_op,
                     std::uint32_t eff_cnt,
                     std::uint32_t data_reg) {
    const std::string_view m = ins.mnemonic;
    const std::string vd = VgprName(ins.mem_vdata, ctx.max_v);
    // PKT-33 (RA K-04): Rdna2_VaDirResolve finds the exact buffer (also within a page several buffers share) and
    // reports an address nothing holds; a write to a buffer kept without UAV access is reported as well.
    const std::string site = std::to_string(ins.pc_dword) + "u";
    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint64_t _gva = " << gva_expr << "; "
       << "uint4 _pe = Rdna2_VaDirResolve(_gva, " << site << "); "
       << "uint _pgo = uint(_gva & 0xFFFFu); uint _pbo = _pe.z; ";
    if (store_ok || atomic_ok) {
        os << "if ((_pe.w & 3u) == 1u) Rdna2_NetReport(" << site << ", "
           << static_cast<std::uint32_t>(NetSiteKind::VaDirReadOnlyWrite) << "u, uint(_gva)); ";
    }
    bool handled = false;
    if (load_ok) {
        if (m.ends_with("_ubyte") || m.ends_with("_sbyte") || m.ends_with("_ushort") || m.ends_with("_sshort")) {
            os << "uint _dw = 0u; if ((_pe.w & 1u) != 0u) { ByteAddressBuffer _gsrv = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.x)]; _dw = _gsrv.Load(_pbo & ~3u); } ";
            if (m.ends_with("_ubyte")) {
                os << vd << " = (_dw >> ((_pgo & 3u) * 8u)) & 0xFFu;";
            } else if (m.ends_with("_sbyte")) {
                os << vd << " = asuint((asint(_dw) << ((3u - (_pgo & 3u)) * 8u)) >> 24);";
            } else if (m.ends_with("_ushort")) {
                os << vd << " = (_dw >> ((_pgo & 2u) * 8u)) & 0xFFFFu;";
            } else {
                os << vd << " = asuint((asint(_dw) << ((2u - (_pgo & 2u)) * 8u)) >> 16);";
            }
        } else if (eff_cnt == 1u) {
            os << "uint _dw = 0u; if ((_pe.w & 1u) != 0u) { ByteAddressBuffer _gsrv = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.x)]; _dw = _gsrv.Load(_pbo & ~3u); } ";
            if (ins.encoding == InstEncoding::Mtbuf) {
                if (ins.mtbuf_ufmt == 25u) {
                    os << "float4 _uf = float4(float(_dw & 0x3FFu) / 1023.0f, float((_dw >> 10) & 0x3FFu) / 1023.0f, float((_dw >> 20) & 0x3FFu) / 1023.0f, float(_dw >> 30) / 3.0f); ";
                } else {
                    os << "float4 _uf = float4(float(_dw & 0xFFu), float((_dw >> 8) & 0xFFu), float((_dw >> 16) & 0xFFu), float(_dw >> 24)) * (1.0f / 255.0f); ";
                }
                static const char* const kXyzw[4] = {"x", "y", "z", "w"};
                for (std::uint32_t k = 0u; k < ins.mem_vdata_width && k < 4u; ++k) {
                    os << VgprName(ins.mem_vdata + k, ctx.max_v) << " = asuint(_uf." << kXyzw[k] << "); ";
                }
            } else {
                os << vd << " = _dw;";
            }
        } else {
            os << "uint _ld_v[" << eff_cnt << "]; ";
            for (std::uint32_t k = 0u; k < eff_cnt; ++k) os << "_ld_v[" << k << "] = 0u; ";
            os << "if ((_pe.w & 5u) == 1u && _pgo <= " << (65536u - eff_cnt * 4u) << "u) { "
               << "ByteAddressBuffer _gsrv = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.x)]; "
               << "uint" << eff_cnt << " _ldv = _gsrv.Load" << eff_cnt << "(_pbo); ";
            static const char* const kXyzw[4] = {"x", "y", "z", "w"};
            for (std::uint32_t k = 0u; k < eff_cnt; ++k) os << "_ld_v[" << k << "] = _ldv." << kXyzw[k] << "; ";
            // PKT-42 (DEC-222): the per-dword slow path (page boundary, extent entry) runs rarely; as a real loop the
            // resolver is inlined once instead of eff_cnt times. A 4-dword load had 5 resolver copies (run #10an:
            // compute shaders of 3.3-3.8 MB DXIL, 1,060 resolver sites in one, 4 min and 8-25 GB in the NVIDIA compiler).
            os << "} else { [loop] for (uint _k = 0u; _k < " << eff_cnt << "u; ++_k) { "
               << "uint64_t _kva = _gva + uint64_t(_k * 4u); "
               << "uint4 _kpe = Rdna2_VaDirResolve(_kva, " << site << "); "
               << "if ((_kpe.w & 1u) != 0u) { ByteAddressBuffer _ksrv = ResourceDescriptorHeap[NonUniformResourceIndex(_kpe.x)]; "
               << "_ld_v[_k] = _ksrv.Load(_kpe.z); } } } ";
            for (std::uint32_t k = 0u; k < eff_cnt; ++k) {
                os << VgprName(ins.mem_vdata + k, ctx.max_v) << " = _ld_v[" << k << "]; ";
            }
        }
        handled = true;
    } else if (store_ok) {
        const std::string sv = VgprName(data_reg, ctx.max_v);
        if (m.ends_with("_byte") || m.ends_with("_short") || m.ends_with("_byte_d16_hi") || m.ends_with("_short_d16_hi")) {
            // PKT-33 (RA P0-03): _D16_HI stores take the high half of the register.
            const bool is_b = m.find("_byte") != std::string_view::npos;
            const std::string src = m.ends_with("_d16_hi") ? "(" + sv + " >> 16)" : sv;
            os << "if ((_pe.w & 2u) != 0u) { RWByteAddressBuffer _guav = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.y)]; "
               << "uint _ao = _pbo & ~3u; uint _sh = (_pgo & " << (is_b ? "3u" : "2u") << ") * 8u; "
               << "uint _msk = ~(" << (is_b ? "0xFFu" : "0xFFFFu") << " << _sh); uint _ins = (" << src << " & "
               << (is_b ? "0xFFu" : "0xFFFFu") << ") << _sh; uint _cur = _guav.Load(_ao); "
               << NetCasLoopHead(ins.pc_dword, NetSiteKind::UavSubDwordCas, true)
               << "uint _want = (_cur & _msk) | _ins; uint _prev = 0u; _guav.InterlockedCompareExchange(_ao, _cur, _want, _prev); "
               << "if (_prev == _cur) break; _cur = _prev; } }";
        } else if (eff_cnt == 1u) {
            os << "if ((_pe.w & 2u) != 0u) { RWByteAddressBuffer _guav = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.y)]; "
               << "_guav.Store(_pbo, " << sv << "); }";
        } else {
            os << "if ((_pe.w & 6u) == 2u && _pgo <= " << (65536u - eff_cnt * 4u) << "u) { "
               << "RWByteAddressBuffer _guav = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.y)]; "
               << "_guav.Store" << eff_cnt << "(_pbo, uint" << eff_cnt << "(";
            for (std::uint32_t k = 0u; k < eff_cnt; ++k) {
                if (k > 0u) os << ", ";
                os << VgprName(data_reg + k, ctx.max_v);
            }
            os << ")); } else { uint _st_v[" << eff_cnt << "] = { ";
            for (std::uint32_t k = 0u; k < eff_cnt; ++k) {
                if (k > 0u) os << ", ";
                os << VgprName(data_reg + k, ctx.max_v);
            }
            os << " }; [loop] for (uint _k = 0u; _k < " << eff_cnt << "u; ++_k) { "  // PKT-42: one resolver copy
               << "uint64_t _kva = _gva + uint64_t(_k * 4u); "
               << "uint4 _kpe = Rdna2_VaDirResolve(_kva, " << site << "); "
               << "if ((_kpe.w & 3u) == 1u) Rdna2_NetReport(" << site << ", "
               << static_cast<std::uint32_t>(NetSiteKind::VaDirReadOnlyWrite) << "u, uint(_kva)); "
               << "if ((_kpe.w & 2u) != 0u) { RWByteAddressBuffer _kuav = ResourceDescriptorHeap[NonUniformResourceIndex(_kpe.y)]; "
               << "_kuav.Store(_kpe.z, _st_v[_k]); } } }";
        }
        handled = true;
    } else if (atomic_ok) {
        const std::string arg_v = VgprName(data_reg, ctx.max_v);
        os << "if ((_pe.w & 2u) != 0u) { RWByteAddressBuffer _guav = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.y)]; ";
        if (atomic_op == "fmin" || atomic_op == "fmax") {
            const char* fn = (atomic_op == "fmin") ? "min" : "max";
            os << "uint _cur = _guav.Load(_pbo); uint _orig = _cur; "
               << NetCasLoopHead(ins.pc_dword, NetSiteKind::UavFloatMinMaxCas, true)
               << "uint _want = asuint(" << fn << "(asfloat(_cur), asfloat(" << arg_v << "))); "
               << "uint _prev = 0u; _guav.InterlockedCompareExchange(_pbo, _cur, _want, _prev); "
               << "_orig = _prev; if (_prev == _cur) break; _cur = _prev; }";
            if (ins.mem_glc) os << " " << vd << " = _orig;";
            handled = true;
        } else {
            const bool signed_minmax = (atomic_op == "smin" || atomic_op == "smax");
            const char* intrinsic = IntegerAtomicIntrinsic(atomic_op);
            if (intrinsic) {
                os << (signed_minmax ? "int _orig = 0; " : "uint _orig = 0u; ")
                   << "_guav." << intrinsic << "(_pbo, ";
                if (atomic_op == "cmpswap") os << VgprName(data_reg + 1u, ctx.max_v) << ", ";
                if (signed_minmax) os << "asint(" << arg_v << ")";
                else if (atomic_op == "sub") os << "0u - " << arg_v;
                else os << arg_v;
                os << ", _orig);";
                if (ins.mem_glc) os << " " << vd << (signed_minmax ? " = asuint(_orig);" : " = _orig;");
                handled = true;
            }
        }
        os << " }";
    }
    os << " }\n";
    return handled;
}

bool EmitRawIntegerAtomic(std::ostringstream& os, const EmitCtx& ctx, const Rdna2Instruction& ins,
                          const std::string& declaration, const std::string& buffer, const std::string& address,
                          unsigned data_reg, const std::string& destination) {
    const std::string_view name = ins.mnemonic;
    const auto prefix = name.find("_atomic_");
    if (prefix == name.npos) return false;
    const auto op = name.substr(prefix + 8);
    const bool signed_minmax = op == "smin" || op == "smax";
    const char* intrinsic = IntegerAtomicIntrinsic(op);
    if (!intrinsic || (op == "cmpswap" && data_reg + 1 >= ctx.max_v)) return false;
    const auto value = VgprName(data_reg, ctx.max_v);
    os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << declaration
       << (signed_minmax ? "int _orig = 0; " : "uint _orig = 0u; ")
       << buffer << "." << intrinsic << "(" << address << ", ";
    if (op == "cmpswap") os << VgprName(data_reg + 1, ctx.max_v) << ", ";
    if (signed_minmax) os << "asint(" << value << ")";
    else if (op == "sub") os << "0u - " << value;
    else os << value;
    os << ", _orig);";
    if (ins.mem_glc) os << " " << destination << (signed_minmax ? " = asuint(_orig);" : " = _orig;");
    os << " }\n";
    return true;
}

// D3D12 takes the signedness of a typed min/max from the UAV. RDNA2 takes it
// from the instruction. Only opposite signedness requires a compare/exchange.
void EmitTypedAtomicBranch(std::ostringstream& os, std::string_view op, const char* intrinsic, bool signed_view,
                           std::uint32_t site_pc) {
    const char* scalar = signed_view ? "int" : "uint";
    const char* bits = signed_view ? "asint" : "asuint";
    os << "RWBuffer<" << scalar << "> _buf = ResourceDescriptorHeap[NonUniformResourceIndex(_slot)]; "
       << scalar << " _old; ";
    const bool opposite_order = signed_view ? (op == "umin" || op == "umax") : (op == "smin" || op == "smax");
    if (opposite_order) {
        const char* order = signed_view ? "asuint" : "asint";
        const char* select = op == "smin" || op == "umin" ? "min" : "max";
        os << "InterlockedOr(_buf[_idx], (" << scalar << ")0, _old); "
           << NetCasLoopHead(site_pc, NetSiteKind::TypedMinMaxCas, true) << "uint _next = asuint(" << select
           << "(" << order << "(_old), " << order << "(_arg))); if (_next == asuint(_old)) break; "
           << scalar << " _prev; InterlockedCompareExchange(_buf[_idx], _old, " << bits
           << "(_next), _prev); if (_prev == _old) break; _old = _prev; } ";
    } else {
        os << intrinsic << "(_buf[_idx], ";
        if (op == "cmpswap") os << bits << "(_cmp), ";
        os << bits << '(' << (op == "sub" ? "0u - _arg" : "_arg") << "), _old); ";
    }
    os << "_prior = asuint(_old); ";
}

bool EmitHeapBufferAtomic(std::ostringstream& os, const EmitCtx& ctx, const Rdna2Instruction& ins,
                          const std::string& slot, const std::string& byte_address) {
    constexpr std::string_view prefix = "buffer_atomic_";
    const std::string_view mnemonic = ins.mnemonic;
    if (!mnemonic.starts_with(prefix)) return false;
    const auto op = mnemonic.substr(prefix.size());
    const char* intrinsic = IntegerAtomicIntrinsic(op);
    const auto data = ins.mem_vdata;
    if (!intrinsic || (op == "cmpswap" && unsigned(data) + 1 >= ctx.max_v)) return false;
    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _slot = Rdna2_HeapSlot(" << slot << ", " << ins.pc_dword
       << "u); uint _idx = (" << byte_address << ") >> 2u; uint _arg = " << VgprName(data, ctx.max_v)
       << "; uint _prior; ";
    if (op == "cmpswap") os << "uint _cmp = " << VgprName(data + 1, ctx.max_v) << "; ";
    os << "if ((_xsx_raw_offsets.Load(_slot * 4u) >> 30u) == 2u) { ";
    EmitTypedAtomicBranch(os, op, intrinsic, true, ins.pc_dword);
    os << "} else { ";
    EmitTypedAtomicBranch(os, op, intrinsic, false, ins.pc_dword);
    os << "} ";
    if (ins.mem_glc) os << VgprName(data, ctx.max_v) << " = _prior; ";
    os << "}\n";
    return true;
}

void EmitHeapTypedBuffer(std::ostringstream& os, const EmitCtx& ctx, const Rdna2Instruction& ins,
                         const std::string& slot, const std::string& element, bool writable, bool store) {
    const auto count = (std::min)(unsigned(ins.mem_vdata_width), 4u);
    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _slot = Rdna2_HeapSlot(" << slot << ", " << ins.pc_dword
       << "u); uint _idx = " << element << "; uint _type = _xsx_raw_offsets.Load(_slot * 4u) >> 30u; uint4 _bits";
    if (store) {
        os << " = uint4(";
        for (unsigned i = 0; i < 4; ++i) {
            if (i) os << ", ";
            os << (i < count ? VgprName(ins.mem_vdata + i, ctx.max_v) : "0u");
        }
        os << ')';
    }
    os << "; ";
    for (const char* scalar : {"uint", "int", "float"}) {
        const std::string_view type = scalar;
        if (type == "uint") os << "if (_type == 1u) { ";
        else if (type == "int") os << "else if (_type == 2u) { ";
        else os << "else { ";
        os << (writable ? "RWBuffer<" : "Buffer<") << scalar
           << "4> _buf = ResourceDescriptorHeap[NonUniformResourceIndex(_slot)]; ";
        if (store) os << "_buf[_idx] = as" << scalar << "(_bits); ";
        else if (writable) os << "_bits = asuint(_buf[_idx]); ";
        else os << "_bits = asuint(_buf.Load(int(_idx))); ";
        os << "} ";
    }
    if (!store) {
        constexpr const char* components[] = {"x", "y", "z", "w"};
        for (unsigned i = 0; i < count; ++i)
            os << VgprName(ins.mem_vdata + i, ctx.max_v) << " = _bits." << components[i] << "; ";
    }
    os << "}\n";
}

const char* AtomicImageType(std::uint32_t kind) noexcept {
    switch (kind) {
        case 1: return "RWTexture1D";
        case 2: return "RWTexture2D";
        case 4: return "RWTexture3D";
        case 6: return "RWTexture1DArray";
        case 7: return "RWTexture2DArray";
        default: return nullptr;
    }
}

bool EmitMimgAccess(std::ostringstream& os,
                    const EmitCtx& ctx,
                    const Rdna2Instruction& ins,
                    const std::string& tex_expr,
                    std::uint32_t res_kind,
                    const std::string& samp_expr,
                    const std::string& cmp_samp_expr,
                    bool inside_varying,
                    DropTracker& dt,
                    bool is_uav_tex = false) {
    if (ins.mem_vdata >= ctx.max_v) {
        dt.Drop(ins, "MIMG vdata out of range");
        return false;
    }
    const std::uint32_t vd = ins.mem_vdata;
    const std::uint8_t dm = ins.mimg_dmask ? ins.mimg_dmask : 0xFu;

    auto coord_int = [&](std::uint32_t logical_idx) -> std::string {
        if (ins.mimg_a16) {
            const std::string reg = MimgAddrReg(ctx, ins, logical_idx >> 1);
            return ((logical_idx & 1u) != 0u) ? ("(int)((" + reg + " >> 16) & 0xFFFFu)")
                                              : ("(int)(" + reg + " & 0xFFFFu)");
        }
        return "asint(" + MimgAddrReg(ctx, ins, logical_idx) + ")";
    };

    if (ins.mnemonic == "image_get_resinfo") {
        os << "{ uint _tw = 0u, _th = 1u, _td = 1u, _tl = 1u; ";
        if (is_uav_tex) {
            if (res_kind == 1u) os << tex_expr << ".GetDimensions(_tw);";
            else if (res_kind == 6u) os << tex_expr << ".GetDimensions(_tw, _td);";
            else if (res_kind == 4u || res_kind == 7u || res_kind == 5u || res_kind == 9u) {
                os << tex_expr << ".GetDimensions(_tw, _th, _td);";
            } else {
                os << tex_expr << ".GetDimensions(_tw, _th);";
            }
        } else {
            const std::string mip_e = "uint(" + coord_int(0) + ")";
            if (res_kind == 1u) os << tex_expr << ".GetDimensions(" << mip_e << ", _tw, _tl);";
            else if (res_kind == 3u) os << tex_expr << ".GetDimensions(_tw, _th, _td);";
            else if (res_kind == 8u) os << "uint _ts = 1u; " << tex_expr << ".GetDimensions(_tw, _th, _td, _ts);";
            else if (res_kind == 4u || res_kind == 7u || res_kind == 9u) {
                os << tex_expr << ".GetDimensions(" << mip_e << ", _tw, _th, _td, _tl);";
            } else if (res_kind == 6u) {
                os << tex_expr << ".GetDimensions(" << mip_e << ", _tw, _td, _tl);";
            } else {
                os << tex_expr << ".GetDimensions(" << mip_e << ", _tw, _th, _tl);";
            }
        }
        os << " float4 _ri = asfloat(uint4(_tw, _th, _td, _tl));";
        EmitMimgResultCommit(os, ctx, ins, "_ri");
        os << " }\n";
        return true;
    }

    if (ins.mnemonic == "image_load" || ins.mnemonic == "image_load_mip" || ins.mnemonic == "image_msaa_load") {
        const bool has_mip = (ins.mnemonic == "image_load_mip");
        os << "{ float4 _img = float4(0.0f, 0.0f, 0.0f, 0.0f); ";
        if (is_uav_tex) {
            if (res_kind == 1u) {
                os << "_img = " << tex_expr << ".Load(int(" << coord_int(0) << "));";
            } else if (res_kind == 6u) {
                os << "_img = " << tex_expr << ".Load(int2(" << coord_int(0) << ", " << coord_int(1) << "));";
            } else if (res_kind == 4u || res_kind == 7u || res_kind == 5u || res_kind == 9u) {
                os << "_img = " << tex_expr << ".Load(int3(" << coord_int(0) << ", " << coord_int(1)
                   << ", " << coord_int(2) << "));";
            } else {
                os << "_img = " << tex_expr << ".Load(int2(" << coord_int(0) << ", " << coord_int(1) << "));";
            }
        } else if (res_kind == 1u) {
            const std::string mp = has_mip ? coord_int(1) : "0";
            os << "_img = " << tex_expr << ".Load(int2(" << coord_int(0) << ", " << mp << "));";
        } else if (res_kind == 3u) {
            os << "_img = " << tex_expr << ".Load(int2(" << coord_int(0) << ", " << coord_int(1) << "), " << coord_int(2) << ");";
        } else if (res_kind == 8u) {
            os << "_img = " << tex_expr << ".Load(int3(" << coord_int(0) << ", " << coord_int(1) << ", " << coord_int(2) << "), " << coord_int(3) << ");";
        } else if (res_kind == 4u || res_kind == 7u) {
            const std::string mp = has_mip ? coord_int(3) : "0";
            os << "_img = " << tex_expr << ".Load(int4(" << coord_int(0) << ", " << coord_int(1)
               << ", " << coord_int(2) << ", " << mp << "));";
        } else if (res_kind == 6u) {
            const std::string mp = has_mip ? coord_int(2) : "0";
            os << "_img = " << tex_expr << ".Load(int3(" << coord_int(0) << ", " << coord_int(1) << ", " << mp << "));";
        } else {
            const std::string mp = has_mip ? coord_int(2) : "0";
            os << "_img = " << tex_expr << ".Load(int3(" << coord_int(0) << ", " << coord_int(1) << ", " << mp << "));";
        }
        EmitMimgResultCommit(os, ctx, ins, "_img");
        os << " }\n";
        return true;
    }

    if (ins.mnemonic == "image_store" || ins.mnemonic == "image_store_mip") {
        std::string vals[4] = {"0.0f", "0.0f", "0.0f", "0.0f"};
        std::uint32_t slot = vd;
        for (int c = 0; c < 4; ++c) {
            if ((dm & (1u << c)) != 0u && slot < ctx.max_v) {
                if (ins.mimg_d16) {
                    const std::string r = VgprName(vd + (static_cast<std::uint32_t>(c) >> 1), ctx.max_v);
                    vals[c] = (c & 1) ? ("f16tof32((" + r + " >> 16) & 0xFFFFu)") : ("f16tof32(" + r + " & 0xFFFFu)");
                } else {
                    vals[c] = "asfloat(" + VgprName(slot++, ctx.max_v) + ")";
                }
            }
        }
        const std::string v4 = "float4(" + vals[0] + ", " + vals[1] + ", " + vals[2] + ", " + vals[3] + ")";
        os << "if (" << EmitLaneActiveExpr(ctx) << ") { ";
        if (res_kind == 1u) os << tex_expr << "[uint(" << coord_int(0) << ")] = " << v4 << ";";
        else if (res_kind == 4u || res_kind == 7u || res_kind == 5u || res_kind == 9u) {
            os << tex_expr << "[uint3(" << coord_int(0) << ", " << coord_int(1) << ", " << coord_int(2) << ")] = " << v4 << ";";
        } else {
            os << tex_expr << "[uint2(" << coord_int(0) << ", " << coord_int(1) << ")] = " << v4 << ";";
        }
        os << " }\n";
        return true;
    }

    if (ins.mnemonic == "image_atomic_cmpswap") {
        // 32-bit form (DMASK = 3): MEM = (MEM == DATA[1]) ? DATA[0] : MEM, returns the old value.
        if (!AtomicImageType(res_kind) || ins.mimg_raw_dmask != 3u || ins.mimg_d16 || vd + 1u >= ctx.max_v) return false;
        std::string coord = coord_int(0);
        if (res_kind == 2u || res_kind == 6u) coord = "uint2(" + coord + ", " + coord_int(1) + ")";
        if (res_kind == 4u || res_kind == 7u) coord = "uint3(" + coord + ", " + coord_int(1) + ", " + coord_int(2) + ")";
        os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _orig; InterlockedCompareExchange(" << tex_expr << "[" << coord
           << "], " << VgprName(vd + 1u, ctx.max_v) << ", " << VgprName(vd, ctx.max_v) << ", _orig);";
        if (ins.mem_glc) os << " " << VgprName(vd, ctx.max_v) << " = _orig;";
        os << " }\n";
        return true;
    }

    if (const auto* op = UnsignedImageAtomic(ins.mnemonic)) {
        const bool wide = ins.mimg_raw_dmask == 3u;
        if (!AtomicImageType(res_kind) || (!wide && ins.mimg_raw_dmask != 1u) || ins.mimg_d16 ||
            (wide && (ctx.max_sm_minor < 6u || vd + 1u >= ctx.max_v))) return false;
        std::string coord = coord_int(0);
        if (res_kind == 2u || res_kind == 6u) coord = "uint2(" + coord + ", " + coord_int(1) + ")";
        if (res_kind == 4u || res_kind == 7u) coord = "uint3(" + coord + ", " + coord_int(1) + ", " + coord_int(2) + ")";
        const auto low = VgprName(vd, ctx.max_v);
        const auto high = wide ? VgprName(vd + 1u, ctx.max_v) : std::string{};
        os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << (wide ? "uint64_t" : "uint")
           << " _orig; " << op << "(" << tex_expr << "[" << coord << "], ";
        if (wide) os << "((uint64_t(" << high << ") << 32) | uint64_t(" << low << "))";
        else os << low;
        os << ", _orig);";
        if (ins.mem_glc) {
            os << " " << low << " = uint(_orig);";
            if (wide) os << " " << high << " = uint(_orig >> 32);";
        }
        os << " }\n";
        return true;
    }

    // Gemeinsame Zerlegung der MIMG-Adressoperanden fuer image_sample*, image_gather4* und image_get_lod
    if ((ins.mnemonic.find("image_sample") == 0 || ins.mnemonic.find("image_gather4") == 0 ||
         ins.mnemonic == "image_get_lod") &&
        res_kind != 3u && res_kind != 8u) {
        const bool is_gather = (ins.mnemonic.find("image_gather4") == 0);
        const bool is_get_lod = (ins.mnemonic == "image_get_lod");
        bool has_o = false, has_b = false, has_c = false, has_d = false, has_l = false, has_lz = false, has_cl = false,
             has_g16 = false;
        std::size_t pos = ins.mnemonic.find('_', 6u);
        while (pos != std::string::npos) {
            const std::size_t next = ins.mnemonic.find('_', pos + 1u);
            const std::string tok =
                ins.mnemonic.substr(pos + 1u, (next == std::string::npos) ? std::string::npos : (next - pos - 1u));
            if (tok == "o") has_o = true;
            else if (tok == "b") has_b = true;
            else if (tok == "c") has_c = true;
            else if (tok == "d" || tok == "cd") has_d = true;
            else if (tok == "l") has_l = true;
            else if (tok == "lz") has_lz = true;
            else if (tok == "cl") has_cl = true;
            else if (tok == "g16") has_g16 = true;
            pos = next;
        }

        if (has_c && cmp_samp_expr.empty()) return false;
        if (!has_c && samp_expr.empty()) return false;

        std::uint32_t dw_cur = 0u;
        std::string off_reg_expr;
        std::string bias_expr = "0.0f";
        std::string cmp_expr = "0.0f";
        if (has_o) off_reg_expr = MimgAddrReg(ctx, ins, dw_cur++);
        if (has_b) {
            const std::string br = MimgAddrReg(ctx, ins, dw_cur++);
            bias_expr = ins.mimg_a16 ? ("f16tof32(" + br + " & 0xFFFFu)") : ("asfloat(" + br + ")");
        }
        if (has_c) cmp_expr = "asfloat(" + MimgAddrReg(ctx, ins, dw_cur++) + ")";

        const std::uint32_t grads = (res_kind == 1u || res_kind == 6u) ? 1u : ((res_kind == 4u) ? 3u : 2u);
        const bool half_derivs = (ins.mimg_a16 || has_g16);
        const std::uint32_t deriv_regs_per_axis = half_derivs ? ((grads + 1u) / 2u) : grads;
        std::string deriv_f[6];
        if (has_d) {
            for (std::uint32_t axis = 0u; axis < 2u; ++axis) {
                for (std::uint32_t k = 0u; k < grads; ++k) {
                    const std::uint32_t d = axis * grads + k;
                    if (half_derivs) {
                        const std::string r = MimgAddrReg(ctx, ins, dw_cur + axis * deriv_regs_per_axis + (k >> 1));
                        deriv_f[d] = ((k & 1u) != 0u) ? ("f16tof32((" + r + " >> 16) & 0xFFFFu)")
                                                      : ("f16tof32(" + r + " & 0xFFFFu)");
                    } else {
                        deriv_f[d] = "asfloat(" + MimgAddrReg(ctx, ins, dw_cur + axis * grads + k) + ")";
                    }
                }
            }
            dw_cur += 2u * deriv_regs_per_axis;
        }

        const std::uint32_t n_coords =
            (res_kind == 1u) ? 1u : ((res_kind == 2u || res_kind == 6u) ? 2u : 3u);
        auto tail_f32 = [&](std::uint32_t idx) -> std::string {
            if (ins.mimg_a16) {
                const std::string r = MimgAddrReg(ctx, ins, dw_cur + (idx >> 1));
                return ((idx & 1u) != 0u) ? ("f16tof32((" + r + " >> 16) & 0xFFFFu)")
                                          : ("f16tof32(" + r + " & 0xFFFFu)");
            }
            return "asfloat(" + MimgAddrReg(ctx, ins, dw_cur + idx) + ")";
        };

        std::string c_f[4] = {tail_f32(0),
                              (n_coords > 1u) ? tail_f32(1) : "0.0f",
                              (n_coords > 2u) ? tail_f32(2) : "0.0f",
                              "0.0f"};
        const std::string lod_expr = has_l ? tail_f32(n_coords) : "0.0f";
        const std::string clamp_expr = has_cl ? tail_f32(n_coords + (has_l ? 1u : 0u)) : "0.0f";
        const bool gather_explicit_lod =
            (is_gather && has_l && !has_c && (res_kind == 2u || res_kind == 7u));

        os << "{ ";
        // Dynamischen/statischen 6-Bit-Texel-Offset (_o) exakt in normierten Texturkoordinaten addieren
        if (has_o && !gather_explicit_lod && res_kind != 5u && res_kind != 9u) {
            os << "uint _otw = 1u, _oth = 1u, _otd = 1u; ";
            if (res_kind == 1u) {
                os << tex_expr << ".GetDimensions(_otw); ";
                c_f[0] = "(" + c_f[0] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 0u)) / float(max(1u, _otw)))";
            } else if (res_kind == 6u) {
                os << tex_expr << ".GetDimensions(_otw, _otd); ";
                c_f[0] = "(" + c_f[0] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 0u)) / float(max(1u, _otw)))";
            } else if (res_kind == 4u) {
                os << tex_expr << ".GetDimensions(_otw, _oth, _otd); ";
                c_f[0] = "(" + c_f[0] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 0u)) / float(max(1u, _otw)))";
                c_f[1] = "(" + c_f[1] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 8u)) / float(max(1u, _oth)))";
                c_f[2] = "(" + c_f[2] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 16u)) / float(max(1u, _otd)))";
            } else if (res_kind == 7u) {
                os << tex_expr << ".GetDimensions(_otw, _oth, _otd); ";
                c_f[0] = "(" + c_f[0] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 0u)) / float(max(1u, _otw)))";
                c_f[1] = "(" + c_f[1] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 8u)) / float(max(1u, _oth)))";
            } else {
                os << tex_expr << ".GetDimensions(_otw, _oth); ";
                c_f[0] = "(" + c_f[0] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 0u)) / float(max(1u, _otw)))";
                c_f[1] = "(" + c_f[1] + " + float(Rdna2_SignExt6(" + off_reg_expr + ", 8u)) / float(max(1u, _oth)))";
            }
        }

        std::string uv_var_decl;
        if (res_kind == 5u) {
            uv_var_decl = "float3 _uv = Rdna2_CubeDir(" + c_f[0] + ", " + c_f[1] + ", uint(max(0.0f, " + c_f[2] + ")) & 7u); ";
        } else if (res_kind == 9u) {
            uv_var_decl = "uint _cfs = uint(max(0.0f, " + c_f[2] + ")); float4 _uv = float4(Rdna2_CubeDir(" + c_f[0] + ", " +
                          c_f[1] + ", _cfs & 7u), float(_cfs >> 3u)); ";
        } else if (n_coords == 1u) {
            uv_var_decl = "float _uv = " + c_f[0] + "; ";
        } else if (n_coords == 2u) {
            uv_var_decl = "float2 _uv = float2(" + c_f[0] + ", " + c_f[1] + "); ";
        } else {
            uv_var_decl = "float3 _uv = float3(" + c_f[0] + ", " + c_f[1] + ", " + c_f[2] + "); ";
        }
        os << uv_var_decl;

        if (is_get_lod) {
            if (ctx.stage == ShaderStage::Pixel && !inside_varying) {
                os << "float _lc = " << tex_expr << ".CalculateLevelOfDetail(" << samp_expr << ", _uv); "
                   << "float _lu = " << tex_expr << ".CalculateLevelOfDetailUnclamped(" << samp_expr << ", _uv); "
                   << "float4 _img = float4(_lc, _lu, 0.0f, 0.0f);";
            } else {
                os << "float4 _img = float4(0.0f, 0.0f, 0.0f, 0.0f);";
            }
            EmitMimgResultCommit(os, ctx, ins, "_img", true);
            os << " }\n";
            return true;
        }

        if (is_gather) {
            if (gather_explicit_lod) {
                const char* csel = (dm == 0x2u) ? ".y" : ((dm == 0x4u) ? ".z" : ((dm == 0x8u) ? ".w" : ".x"));
                os << "uint _gmip = uint(round(max(" << lod_expr
                   << (has_cl ? (", " + clamp_expr) : "") << ", 0.0f))); uint _gtw = 1u, _gth = 1u, _gta = 1u, _gtl = 1u; ";
                if (res_kind == 7u) {
                    os << tex_expr << ".GetDimensions(_gmip, _gtw, _gth, _gta, _gtl); ";
                } else {
                    os << tex_expr << ".GetDimensions(_gmip, _gtw, _gth, _gtl); ";
                }
                os << "int _gx0 = int(floor((" << c_f[0] << ") * float(_gtw) - 0.5f))"
                   << (has_o ? (" + Rdna2_SignExt6(" + off_reg_expr + ", 0u)") : "") << "; "
                   << "int _gy0 = int(floor((" << c_f[1] << ") * float(_gth) - 0.5f))"
                   << (has_o ? (" + Rdna2_SignExt6(" + off_reg_expr + ", 8u)") : "") << "; "
                   << "int _gx1 = clamp(_gx0 + 1, 0, int(max(1u, _gtw)) - 1); _gx0 = clamp(_gx0, 0, int(max(1u, _gtw)) - 1); "
                   << "int _gy1 = clamp(_gy0 + 1, 0, int(max(1u, _gth)) - 1); _gy0 = clamp(_gy0, 0, int(max(1u, _gth)) - 1); ";
                if (res_kind == 7u) {
                    os << "int _gsl = clamp(int(round(" << c_f[2] << ")), 0, int(max(1u, _gta)) - 1); "
                       << "float4 _img = float4("
                       << tex_expr << ".Load(int4(_gx0, _gy1, _gsl, int(_gmip)))" << csel << ", "
                       << tex_expr << ".Load(int4(_gx1, _gy1, _gsl, int(_gmip)))" << csel << ", "
                       << tex_expr << ".Load(int4(_gx1, _gy0, _gsl, int(_gmip)))" << csel << ", "
                       << tex_expr << ".Load(int4(_gx0, _gy0, _gsl, int(_gmip)))" << csel << ");";
                } else {
                    os << "float4 _img = float4("
                       << tex_expr << ".Load(int3(_gx0, _gy1, int(_gmip)))" << csel << ", "
                       << tex_expr << ".Load(int3(_gx1, _gy1, int(_gmip)))" << csel << ", "
                       << tex_expr << ".Load(int3(_gx1, _gy0, int(_gmip)))" << csel << ", "
                       << tex_expr << ".Load(int3(_gx0, _gy0, int(_gmip)))" << csel << ");";
                }
            } else if (res_kind == 1u || res_kind == 4u || res_kind == 6u) {
                os << "float4 _img = " << tex_expr << ".SampleLevel(" << samp_expr << ", _uv, 0.0f);";
            } else if (has_c) {
                const char* cgfn = (dm == 0x2u) ? "GatherCmpGreen"
                                 : ((dm == 0x4u) ? "GatherCmpBlue"
                                                  : ((dm == 0x8u) ? "GatherCmpAlpha" : "GatherCmpRed"));
                os << "float4 _img = " << tex_expr << "." << cgfn << "(" << cmp_samp_expr << ", _uv, " << cmp_expr << ");";
            } else {
                const char* gfn = (dm == 0x2u) ? "GatherGreen"
                                : ((dm == 0x4u) ? "GatherBlue"
                                                 : ((dm == 0x8u) ? "GatherAlpha" : "GatherRed"));
                os << "float4 _img = " << tex_expr << "." << gfn << "(" << samp_expr << ", _uv);";
            }
            EmitMimgResultCommit(os, ctx, ins, "_img", true);
            os << " }\n";
            return true;
        }

        // image_sample* Familie (Sample, SampleBias, SampleLevel, SampleGrad, SampleCmp, SampleCmpLevelZero)
        if (has_c) {
            if (ctx.stage == ShaderStage::Pixel && !inside_varying && !has_lz && !has_l && !has_d && !has_b) {
                os << "float _cv = " << tex_expr << ".SampleCmp(" << cmp_samp_expr << ", _uv, " << cmp_expr << "); ";
            } else {
                os << "float _cv = " << tex_expr << ".SampleCmpLevelZero(" << cmp_samp_expr << ", _uv, " << cmp_expr << "); ";
            }
            os << "float4 _img = float4(_cv, _cv, _cv, _cv);";
            EmitMimgResultCommit(os, ctx, ins, "_img");
            os << " }\n";
            return true;
        }

        if (has_d) {
            if (res_kind == 5u || res_kind == 9u) {
                os << "uint _ctw = 1u, _cth = 1u, _cta = 1u, _ctl = 1u; ";
                if (res_kind == 5u) os << tex_expr << ".GetDimensions(0u, _ctw, _cth, _ctl); ";
                else os << tex_expr << ".GetDimensions(0u, _ctw, _cth, _cta, _ctl); ";
                os << "float _clod = log2(max(length(float2(" << deriv_f[0] << ", " << deriv_f[1] << ")), length(float2("
                   << deriv_f[2] << ", " << deriv_f[3] << "))) * float(max(1u, _ctw))); ";
                if (has_cl) os << "_clod = max(_clod, " << clamp_expr << "); ";
                os << "float4 _img = " << tex_expr << ".SampleLevel(" << samp_expr << ", _uv, _clod);";
            } else {
                std::string ddx_e, ddy_e;
                if (res_kind == 1u || res_kind == 6u) {
                    ddx_e = deriv_f[0];
                    ddy_e = deriv_f[1];
                } else if (res_kind == 4u) {
                    ddx_e = "float3(" + deriv_f[0] + ", " + deriv_f[1] + ", " + deriv_f[2] + ")";
                    ddy_e = "float3(" + deriv_f[3] + ", " + deriv_f[4] + ", " + deriv_f[5] + ")";
                } else {
                    ddx_e = "float2(" + deriv_f[0] + ", " + deriv_f[1] + ")";
                    ddy_e = "float2(" + deriv_f[2] + ", " + deriv_f[3] + ")";
                }
                if (has_cl) {
                    os << "float4 _img = " << tex_expr << ".SampleGrad(" << samp_expr << ", _uv, " << ddx_e << ", " << ddy_e
                       << ", int2(0, 0), " << clamp_expr << ");";
                } else {
                    os << "float4 _img = " << tex_expr << ".SampleGrad(" << samp_expr << ", _uv, " << ddx_e << ", " << ddy_e << ");";
                }
            }
        } else if (has_lz) {
            os << "float4 _img = " << tex_expr << ".SampleLevel(" << samp_expr << ", _uv, 0.0f);";
        } else if (has_l) {
            os << "float4 _img = " << tex_expr << ".SampleLevel(" << samp_expr << ", _uv, " << lod_expr << ");";
        } else if (ctx.stage == ShaderStage::Pixel) {
            if (!inside_varying) {
                if (has_b) {
                    os << "float4 _img = " << tex_expr << ".SampleBias(" << samp_expr << ", _uv, " << bias_expr << ");";
                } else {
                    os << "float4 _img = " << tex_expr << ".Sample(" << samp_expr << ", _uv);";
                }
            } else {
                // Innerhalb divergenter EXEC/VCC-Zweige oder Schleifen (390x im Korpus):
                // 2x2-Pixel-Quad-Ableitungen via QuadReadAcrossX/Y + SampleGrad (vermeidet DXC X4014!)
                const std::string scale_e = has_b ? (" * exp2(" + bias_expr + ")") : std::string();
                std::string qdx, qdy;
                if (res_kind == 1u) {
                    qdx = "Rdna2_QuadDdx1(_uv)" + scale_e;
                    qdy = "Rdna2_QuadDdy1(_uv)" + scale_e;
                } else if (res_kind == 6u) {
                    qdx = "Rdna2_QuadDdx1(_uv.x)" + scale_e;
                    qdy = "Rdna2_QuadDdy1(_uv.x)" + scale_e;
                } else if (res_kind == 4u || res_kind == 5u) {
                    qdx = "Rdna2_QuadDdx3(_uv)" + scale_e;
                    qdy = "Rdna2_QuadDdy3(_uv)" + scale_e;
                } else if (res_kind == 9u) {
                    qdx = "Rdna2_QuadDdx3(_uv.xyz)" + scale_e;
                    qdy = "Rdna2_QuadDdy3(_uv.xyz)" + scale_e;
                } else if (res_kind == 7u) {
                    qdx = "Rdna2_QuadDdx2(_uv.xy)" + scale_e;
                    qdy = "Rdna2_QuadDdy2(_uv.xy)" + scale_e;
                } else {
                    qdx = "Rdna2_QuadDdx2(_uv)" + scale_e;
                    qdy = "Rdna2_QuadDdy2(_uv)" + scale_e;
                }
                os << "float4 _img = " << tex_expr << ".SampleGrad(" << samp_expr << ", _uv, " << qdx << ", " << qdy << ");";
            }
        } else {
            // VS / CS besitzen keine impliziten Screen-Space-Derivate -> explizites LOD (0.0 bzw. Bias)
            os << "float4 _img = " << tex_expr << ".SampleLevel(" << samp_expr << ", _uv, "
               << (has_b ? bias_expr : "0.0f") << ");";
        }
        EmitMimgResultCommit(os, ctx, ins, "_img");
        os << " }\n";
        return true;
    }

    return false;
}

bool EmitInstructionHlsl(std::ostringstream& os,
                         const EmitCtx& ctx,
                         const Rdna2Instruction& ins,
                         SgprProvenance& prov,
                         bool& lds_dirty_since_sync,
                         DropTracker& dt,
                         bool inside_varying = false,
                         bool is_vop3_enc = false) {
    const bool is_vop3 = is_vop3_enc || (ins.encoding == InstEncoding::Vop3);
    const std::string raw0 = EmitOperandAsU32(ctx, ins, ins.src0, dt);
    const std::string raw1 = EmitOperandAsU32(ctx, ins, ins.src1, dt);
    const std::string raw2 = EmitOperandAsU32(ctx, ins, ins.src2, dt);

    std::string s0u = raw0;
    std::string s1u = raw1;
    const std::string s2u = raw2;
    std::string dpp_extra_cond;

    if (ins.sub_encoding == InstSubEncoding::Sdwa) {
        s0u = "Rdna2_ExtractSdwa(" + raw0 + ", " + std::to_string(ins.sdwa_src0_sel & 7u) + "u, " +
              (ins.src0.sext ? "true" : "false") + ")";
        s1u = "Rdna2_ExtractSdwa(" + raw1 + ", " + std::to_string(ins.sdwa_src1_sel & 7u) + "u, " +
              (ins.src1.sext ? "true" : "false") + ")";
    } else if (ins.sub_encoding == InstSubEncoding::Dpp16) {
        os << "bool _dpp_we_" << ins.pc_dword << " = Rdna2_Dpp16We("
           << static_cast<unsigned>(ins.dpp_row_mask) << "u, "
           << static_cast<unsigned>(ins.dpp_bank_mask) << "u);\n";
        // PKT-33 (RA P1-12): a control the gfx10 encoding does not define (the GFX9 wave shifts and row broadcasts)
        // is refused with a report instead of running as identity.
        const std::uint32_t dc = ins.dpp_ctrl;
        const bool known_ctrl = dc < 0x100u || (dc >= 0x101u && dc <= 0x10Fu) || (dc >= 0x111u && dc <= 0x11Fu) ||
                                (dc >= 0x121u && dc <= 0x12Fu) || dc == 0x140u || dc == 0x141u ||
                                (dc >= 0x150u && dc <= 0x16Fu);
        if (!known_ctrl) dt.Drop(ins, "DPP16 control not defined for gfx10");
        os << "bool _dpp_ok_" << ins.pc_dword << " = true;\n";
        os << "uint _dpp_s0_" << ins.pc_dword << " = Rdna2_Dpp16Src(" << raw0 << ", " << ins.dpp_ctrl << "u, "
           << (ins.dpp_bound_ctrl ? "true" : "false") << ", " << (ins.dpp_fi ? "true" : "false") << ", "
           << EmitLaneActiveExpr(ctx) << ", _dpp_ok_" << ins.pc_dword << ");\n";
        s0u = "_dpp_s0_" + std::to_string(ins.pc_dword);
        dpp_extra_cond = "(_dpp_we_" + std::to_string(ins.pc_dword) + " && _dpp_ok_" + std::to_string(ins.pc_dword) + ")";
    } else if (ins.sub_encoding == InstSubEncoding::Dpp8 || ins.sub_encoding == InstSubEncoding::Dpp8Fi) {
        std::uint32_t sel24 = 0u;
        for (int i = 0; i < 8; ++i) sel24 |= (static_cast<std::uint32_t>(ins.dpp8_lanes[i] & 7u) << (i * 3));
        char hex[16]{};
        std::snprintf(hex, sizeof(hex), "0x%06Xu", sel24);
        // AUD-42 A42-03: read the source lane before the EXEC-predicated write, like DPP16. Inside `cond ? (..) : vD`
        // (HLSL 2021 evaluates only the chosen operand) WaveReadLaneAt ran in active lanes only, and reading an
        // inactive lane is undefined; the guest reads the VGPR of every source lane (see rdna2_interpreter).
        os << "uint _dpp8_s0_" << ins.pc_dword << " = Rdna2_Dpp8Src(" << raw0 << ", " << hex << ");\n";
        s0u = "_dpp8_s0_" + std::to_string(ins.pc_dword);
    }

    const std::string s0f_bits = ApplyFloatBitModsExpr(s0u, ins.src0);
    const std::string s1f_bits = ApplyFloatBitModsExpr(s1u, ins.src1);
    const std::string s2f_bits = ApplyFloatBitModsExpr(s2u, ins.src2);
    const std::string s0f = "asfloat(" + s0f_bits + ")";
    const std::string s1f = "asfloat(" + s1f_bits + ")";
    const std::string s2f = "asfloat(" + s2f_bits + ")";

    const SgprProvenance pre_prov = prov;
    StepProvenanceForInst(ins, *ctx.container, *ctx.decl_resources, prov);

    const std::string& m = ins.mnemonic;
    bool handled = false;

    switch (ins.encoding) {
        case InstEncoding::Sopp: {
            if (ins.opcode == 0u || ins.opcode == 12u || ins.opcode == 32u || ins.opcode == 33u || ins.opcode == 35u) {
                handled = true; // s_nop / s_waitcnt / s_inst_prefetch / s_clause / s_waitcnt_depctr
            } else if (ins.opcode == 1u || ins.opcode == 2u || (ins.opcode >= 4u && ins.opcode <= 9u)) {
                handled = true; // Kontrollfluss wird vom StructuredStmt-Baum emittiert
            } else if (ins.opcode == 10u && (ctx.stage == ShaderStage::Compute || ctx.stage == ShaderStage::Mesh)) {
                // s_barrier. The guest orders memory around it with s_waitcnt. In HLSL only the
                // device-memory variant orders UAV accesses between the threads of a group;
                // GroupMemoryBarrierWithGroupSync covers groupshared memory only.
                if (ctx.stage == ShaderStage::Compute && ctx.writes_global_memory) os << "AllMemoryBarrierWithGroupSync();\n";
                else if (ctx.stage == ShaderStage::Compute || ctx.uses_lds) os << "GroupMemoryBarrierWithGroupSync();\n";
                lds_dirty_since_sync = false;
                handled = true;
            } else if (ctx.stage == ShaderStage::Mesh && m == "s_sendmsg" && ins.uimm16 == 9u) {
                os << "if (" << EmitLaneActiveExpr(ctx) << ") _xsx_mesh_count = m0;\n";
                handled = true;
            }
            break;
        }

        case InstEncoding::Sop1: {
            if (m == "s_mov_b32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, s0u, dt) << "\n";
                handled = true;
            } else if (m == "s_wqm_b32") {
                const std::string wexpr = (ctx.stage == ShaderStage::Pixel)
                                              ? ("Rdna2_QuadAny((" + s0u + ") != 0u) ? 0xFFFFFFFFu : 0u")
                                              : s0u;
                os << "{ uint _wq = (" << wexpr << "); " << EmitScalarAssignU32(ctx, ins, ins.dst, "_wq", dt)
                   << " scc = " << MaskAwareSccAny(ctx, TouchesLaneMask(ctx, ins), "_wq != 0u") << "; }\n";
                handled = true;
            } else if (m == "s_mov_b64") {
                const std::string lo = EmitPairElemU32(ctx, ins, ins.src0, 0, dt);
                const std::string hi = EmitPairElemU32(ctx, ins, ins.src0, 1, dt);
                os << EmitPairAssignU32(ctx, ins, ins.dst, lo, hi, dt) << "\n";
                handled = true;
            } else if (m == "s_wqm_b64") {
                const std::string lo = EmitPairElemU32(ctx, ins, ins.src0, 0, dt);
                const std::string hi = EmitPairElemU32(ctx, ins, ins.src0, 1, dt);
                if (ctx.stage == ShaderStage::Pixel) {
                    os << "{ uint _wm = Rdna2_QuadAny(((" << lo << ") | (" << hi << ")) != 0u) ? 0xFFFFFFFFu : 0u; "
                       << EmitPairAssignU32(ctx, ins, ins.dst, "_wm", "_wm", dt)
                       << " scc = (_wm != 0u) ? 1u : 0u; }\n";
                } else {
                    os << EmitPairAssignU32(ctx, ins, ins.dst, lo, hi, dt) << " scc = "
                       << MaskAwareSccAny(ctx, TouchesLaneMask(ctx, ins), "((" + lo + ") | (" + hi + ")) != 0u") << ";\n";
                }
                handled = true;
            } else if (m == "s_not_b32") {
                os << "{ uint _r = ~(" << s0u << "); " << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt)
                   << " scc = " << MaskAwareSccAny(ctx, TouchesLaneMask(ctx, ins), "_r != 0u") << "; }\n";
                handled = true;
            } else if (m == "s_not_b64") {
                const std::string lo = "~(" + EmitPairElemU32(ctx, ins, ins.src0, 0, dt) + ")";
                const std::string hi = "~(" + EmitPairElemU32(ctx, ins, ins.src0, 1, dt) + ")";
                os << "{ uint _nlo = " << lo << "; uint _nhi = " << hi << "; "
                   << EmitPairAssignU32(ctx, ins, ins.dst, "_nlo", "_nhi", dt)
                   << " scc = " << MaskAwareSccAny(ctx, TouchesLaneMask(ctx, ins), "(_nlo | _nhi) != 0u") << "; }\n";
                handled = true;
            } else if (m == "s_brev_b64") {
                const std::string lo = EmitPairElemU32(ctx, ins, ins.src0, 0, dt);
                const std::string hi = EmitPairElemU32(ctx, ins, ins.src0, 1, dt);
                os << "{ uint _rlo = reversebits(" << hi << "); uint _rhi = reversebits(" << lo << "); "
                   << EmitPairAssignU32(ctx, ins, ins.dst, "_rlo", "_rhi", dt) << " }\n";
                handled = true;
            } else if (m == "s_sext_i32_i16") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(asint((" + s0u + ") << 16) >> 16)", dt) << "\n";
                handled = true;
            } else if (m == "s_bitreplicate_b64_b32") {
                os << "{ uint _brs = (" << s0u << "); uint _brlo = Rdna2_BitReplicate16(_brs); uint _brhi = Rdna2_BitReplicate16(_brs >> 16); "
                   << EmitPairAssignU32(ctx, ins, ins.dst, "_brlo", "_brhi", dt) << " }\n";
                handled = true;
            } else if (m == "s_brev_b32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "reversebits(" + s0u + ")", dt) << "\n";
                handled = true;
            } else if (m == "s_bcnt1_i32_b32") {
                // AUD-42 A42-05: a mask (also a copy in an SGPR) counts the guest wave's lanes.
                const bool guest_mask = ctx.wave_uniform_branches && (LaneMaskBits(ctx, ins) & kMaskSrc0) != 0u;
                // A42-07: in wave-uniform programs the analysis decides (a scalar in vcc_lo counts its own bits).
                const std::string src_expr = guest_mask ? ("countbits(" + GuestMaskOperand(ctx, ins, kMaskSrc0, s0u) + ")")
                    : (!ctx.is_class_c && !ctx.wave_uniform_branches &&
                    (ins.src0.kind == OperandKind::SpecialExecLo || ins.src0.kind == OperandKind::SpecialVccLo))
                    ? (ctx.stage == ShaderStage::Pixel   // PKT-38: helper lanes take their quad's count
                           ? ("Rdna2_PsQuadScalar(WaveActiveCountBits((" + s0u + ") != 0u))")
                           : ("WaveActiveCountBits((" + s0u + ") != 0u)"))
                    : ("countbits(" + s0u + ")");
                os << "{ uint _c = " << src_expr << "; " << EmitScalarAssignU32(ctx, ins, ins.dst, "_c", dt)
                   << " scc = (_c != 0u) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_bcnt1_i32_b64") {
                const std::string lo = GuestMaskOperand(ctx, ins, kMaskSrc0, EmitPairElemU32(ctx, ins, ins.src0, 0, dt));
                const std::string hi = GuestMaskOperand(ctx, ins, kMaskSrc0, EmitPairElemU32(ctx, ins, ins.src0, 1, dt), true);
                os << "{ uint _c = countbits(" << lo << ") + countbits(" << hi << "); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_c", dt) << " scc = (_c != 0u) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_ff1_i32_b32") {
                os << "{ uint _s = (" << GuestMaskOperand(ctx, ins, kMaskSrc0, s0u)
                   << "); uint _f = (_s != 0u) ? firstbitlow(_s) : 0xFFFFFFFFu; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_f", dt) << " }\n";
                handled = true;
            } else if (m == "s_ff1_i32_b64") {
                const std::string lo = GuestMaskOperand(ctx, ins, kMaskSrc0, EmitPairElemU32(ctx, ins, ins.src0, 0, dt));
                const std::string hi = GuestMaskOperand(ctx, ins, kMaskSrc0, EmitPairElemU32(ctx, ins, ins.src0, 1, dt), true);
                if (ctx.is_class_c) {
                    os << EmitScalarAssignU32(ctx, ins, ins.dst, "W64_Ff1_64(" + lo + ", " + hi + ")", dt) << "\n";
                } else {
                    os << "{ uint _lo = (" << lo << "); uint _hi = (" << hi
                       << "); uint _f = (_lo != 0u) ? firstbitlow(_lo) : ((_hi != 0u) ? (32u + firstbitlow(_hi)) : 0xFFFFFFFFu); "
                       << EmitScalarAssignU32(ctx, ins, ins.dst, "_f", dt) << " }\n";
                }
                handled = true;
            } else if (m == "s_flbit_i32_b32") {
                os << "{ uint _s = (" << GuestMaskOperand(ctx, ins, kMaskSrc0, s0u)
                   << "); uint _f = (_s != 0u) ? (31u - firstbithigh(_s)) : 0xFFFFFFFFu; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_f", dt) << " }\n";
                handled = true;
            } else if (m == "s_flbit_i32_b64") {
                const std::string lo = GuestMaskOperand(ctx, ins, kMaskSrc0, EmitPairElemU32(ctx, ins, ins.src0, 0, dt));
                const std::string hi = GuestMaskOperand(ctx, ins, kMaskSrc0, EmitPairElemU32(ctx, ins, ins.src0, 1, dt), true);
                if (ctx.is_class_c) {
                    os << EmitScalarAssignU32(ctx, ins, ins.dst, "W64_Flbit64(" + lo + ", " + hi + ")", dt) << "\n";
                } else {
                    os << "{ uint _lo = (" << lo << "); uint _hi = (" << hi
                       << "); uint _f = (_hi != 0u) ? (31u - firstbithigh(_hi)) : ((_lo != 0u) ? (63u - firstbithigh(_lo)) : 0xFFFFFFFFu); "
                       << EmitScalarAssignU32(ctx, ins, ins.dst, "_f", dt) << " }\n";
                }
                handled = true;
            } else if (m == "s_bitset1_b32" || m == "s_bitset0_b32") {
                const std::string cur = EmitOperandAsU32(ctx, ins, ins.dst, dt);
                const std::string bit = "(1u << ((" + s0u + ") & 31u))";
                const std::string nr = (m == "s_bitset1_b32") ? ("(" + cur + " | " + bit + ")") : ("(" + cur + " & ~" + bit + ")");
                os << EmitScalarAssignU32(ctx, ins, ins.dst, nr, dt) << "\n";
                handled = true;
            } else if (m == "s_abs_i32") {
                os << "{ int _x = asint(" << s0u << "); uint _r = asuint(_x < 0 ? -_x : _x); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt) << " scc = (_r != 0u) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_getpc_b64") {
                os << EmitPairAssignU32(ctx, ins, ins.dst,
                                        std::to_string((ins.pc_dword + 1u) * 4u) + "u",
                                        "0x50430000u", dt) << "\n";
                handled = true;
            } else if (m == "s_swappc_b64") {
                // VS Fetch-Shader-Prolog bereits im Funktionskopf ausgefuehrt. PKT-33 (RA S-02): anywhere else it
                // calls a subroutine that is not translated; refused with a report instead of skipped.
                if (ctx.stage != ShaderStage::Vertex || ins.pc_dword != 0u)
                    dt.Drop(ins, "s_swappc_b64 outside the vertex fetch prologue");
                handled = true;
            } else if (m == "s_setpc_b64" && ins.branch_target_dword >= 0) {
                handled = true; // Statisch aufgeloester PC-relativer Langsprung (als echte CFG-Kante strukturiert)
            } else if (m.find("saveexec") != std::string::npos || m.find("wrexec") != std::string::npos) {
                const bool b32 = m.find("_b32") != std::string::npos;
                const bool is_wr = m.find("wrexec") != std::string::npos;
                auto combine_op = [&](const std::string& sv, const std::string& ev) -> std::string {
                    if (m.find("s_and_") == 0) return "(" + sv + " & " + ev + ")";
                    if (m.find("s_or_") == 0) return "(" + sv + " | " + ev + ")";
                    if (m.find("s_xor_") == 0) return "(" + sv + " ^ " + ev + ")";
                    if (m.find("s_andn2_") == 0) return "(" + sv + " & ~(" + ev + "))";
                    if (m.find("s_orn2_") == 0) return "(" + sv + " | ~(" + ev + "))";
                    if (m.find("s_nand_") == 0) return "~(" + sv + " & " + ev + ")";
                    if (m.find("s_nor_") == 0) return "~(" + sv + " | " + ev + ")";
                    if (m.find("s_xnor_") == 0) return "~(" + sv + " ^ " + ev + ")";
                    if (m.find("s_andn1_") == 0) return "(~(" + sv + ") & " + ev + ")";
                    return "(~(" + sv + ") | " + ev + ")";
                };
                if (b32) {
                    os << "{ uint _oe = exec_lo; uint _ne = " << combine_op(s0u, "_oe") << "; "
                       << EmitScalarAssignU32(ctx, ins, ins.dst, is_wr ? "_ne" : "_oe", dt)
                       << " exec_lo = _ne; scc = " << MaskAwareSccAny(ctx, true, "_ne != 0u") << "; }\n";
                } else {
                    const std::string m_lo = EmitPairElemU32(ctx, ins, ins.src0, 0, dt);
                    const std::string m_hi = EmitPairElemU32(ctx, ins, ins.src0, 1, dt);
                    os << "{ uint _oelo = exec_lo; uint _oehi = exec_hi; "
                       << "uint _nelo = " << combine_op(m_lo, "_oelo") << "; "
                       << "uint _nehi = " << combine_op(m_hi, "_oehi") << "; "
                       << EmitPairAssignU32(ctx, ins, ins.dst, is_wr ? "_nelo" : "_oelo", is_wr ? "_nehi" : "_oehi", dt)
                       << " exec_lo = _nelo; exec_hi = _nehi; scc = " << MaskAwareSccAny(ctx, true, "(_nelo | _nehi) != 0u")
                       << "; }\n";
                }
                handled = true;
            }
            break;
        }

        case InstEncoding::Sop2: {
            if (m.find("_b64") != std::string::npos) {
                const std::string a0 = EmitPairElemU32(ctx, ins, ins.src0, 0, dt);
                const std::string a1 = EmitPairElemU32(ctx, ins, ins.src0, 1, dt);
                const std::string b0 = EmitPairElemU32(ctx, ins, ins.src1, 0, dt);
                const std::string b1 = EmitPairElemU32(ctx, ins, ins.src1, 1, dt);
                if (m == "s_cselect_b64") {
                    os << EmitPairAssignU32(ctx, ins, ins.dst,
                                            "(scc != 0u) ? (" + a0 + ") : (" + b0 + ")",
                                            "(scc != 0u) ? (" + a1 + ") : (" + b1 + ")", dt) << "\n";
                    handled = true;
                } else if (m == "s_lshl_b64" || m == "s_lshr_b64") {
                    const char* sh_op = (m == "s_lshl_b64") ? " << " : " >> ";
                    os << "{ uint64_t _p = ((uint64_t(" << a1 << ") << 32) | uint64_t(" << a0 << "))"
                       << sh_op << "((" << s1u << ") & 63u); uint _lo = uint(_p); uint _hi = uint(_p >> 32); "
                       << EmitPairAssignU32(ctx, ins, ins.dst, "_lo", "_hi", dt)
                       << " scc = ((_lo | _hi) != 0u) ? 1u : 0u; }\n";
                    handled = true;
                } else {
                    auto op64 = [&](const std::string& x, const std::string& y) -> std::string {
                        if (m == "s_and_b64") return "(" + x + " & " + y + ")";
                        if (m == "s_or_b64") return "(" + x + " | " + y + ")";
                        if (m == "s_xor_b64") return "(" + x + " ^ " + y + ")";
                        if (m == "s_andn2_b64") return "(" + x + " & ~(" + y + "))";
                        if (m == "s_orn2_b64") return "(" + x + " | ~(" + y + "))";
                        if (m == "s_nand_b64") return "~(" + x + " & " + y + ")";
                        if (m == "s_nor_b64") return "~(" + x + " | " + y + ")";
                        return "~(" + x + " ^ " + y + ")";
                    };
                    os << "{ uint _lo = " << op64(a0, b0) << "; uint _hi = " << op64(a1, b1) << "; "
                       << EmitPairAssignU32(ctx, ins, ins.dst, "_lo", "_hi", dt)
                       << " scc = " << MaskAwareSccAny(ctx, TouchesLaneMask(ctx, ins), "(_lo | _hi) != 0u") << "; }\n";
                    handled = true;
                }
                break;
            }

            if (m == "s_add_u32") {
                os << "{ uint _a = (" << s0u << "), _b = (" << s1u << "), _r = _a + _b; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt) << " scc = (_r < _a) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_sub_u32") {
                os << "{ uint _a = (" << s0u << "), _b = (" << s1u << "), _r = _a - _b; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt) << " scc = (_a < _b) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_add_i32") {
                os << "{ int _a = asint(" << s0u << "), _b = asint(" << s1u << "), _r = _a + _b; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(_r)", dt)
                   << " scc = (((_a ^ _r) & (_b ^ _r)) < 0) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_sub_i32") {
                os << "{ int _a = asint(" << s0u << "), _b = asint(" << s1u << "), _r = _a - _b; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(_r)", dt)
                   << " scc = (((_a ^ _b) & (_a ^ _r)) < 0) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_addc_u32") {
                os << "{ uint64_t _sum = uint64_t(" << s0u << ") + uint64_t(" << s1u << ") + uint64_t((scc != 0u) ? 1u : 0u); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "uint(_sum)", dt) << " scc = ((_sum >> 32) != 0u) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_subb_u32") {
                os << "{ uint64_t _a = uint64_t(" << s0u << "), _b = uint64_t(" << s1u << ") + uint64_t((scc != 0u) ? 1u : 0u); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "uint(_a - _b)", dt) << " scc = (_a < _b) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_min_i32") {
                os << "{ int _a = asint(" << s0u << "), _b = asint(" << s1u << "); scc = (_a < _b) ? 1u : 0u; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(min(_a, _b))", dt) << " }\n";
                handled = true;
            } else if (m == "s_min_u32") {
                os << "{ uint _a = (" << s0u << "), _b = (" << s1u << "); scc = (_a < _b) ? 1u : 0u; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "min(_a, _b)", dt) << " }\n";
                handled = true;
            } else if (m == "s_max_i32") {
                os << "{ int _a = asint(" << s0u << "), _b = asint(" << s1u << "); scc = (_a > _b) ? 1u : 0u; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(max(_a, _b))", dt) << " }\n";
                handled = true;
            } else if (m == "s_max_u32") {
                os << "{ uint _a = (" << s0u << "), _b = (" << s1u << "); scc = (_a > _b) ? 1u : 0u; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "max(_a, _b)", dt) << " }\n";
                handled = true;
            } else if (m == "s_cselect_b32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "(scc != 0u) ? (" + s0u + ") : (" + s1u + ")", dt) << "\n";
                handled = true;
            } else if (m == "s_and_b32" || m == "s_or_b32" || m == "s_xor_b32" ||
                       m == "s_andn2_b32" || m == "s_orn2_b32" || m == "s_nand_b32" ||
                       m == "s_nor_b32" || m == "s_xnor_b32" ||
                       m == "s_lshl_b32" || m == "s_lshr_b32" || m == "s_ashr_i32") {
                std::string e;
                if (m == "s_and_b32") e = "(" + s0u + ") & (" + s1u + ")";
                else if (m == "s_or_b32") e = "(" + s0u + ") | (" + s1u + ")";
                else if (m == "s_xor_b32") e = "(" + s0u + ") ^ (" + s1u + ")";
                else if (m == "s_andn2_b32") e = "(" + s0u + ") & ~(" + s1u + ")";
                else if (m == "s_orn2_b32") e = "(" + s0u + ") | ~(" + s1u + ")";
                else if (m == "s_nand_b32") e = "~((" + s0u + ") & (" + s1u + "))";
                else if (m == "s_nor_b32") e = "~((" + s0u + ") | (" + s1u + "))";
                else if (m == "s_xnor_b32") e = "~((" + s0u + ") ^ (" + s1u + "))";
                else if (m == "s_lshl_b32") e = "(" + s0u + ") << ((" + s1u + ") & 31u)";
                else if (m == "s_lshr_b32") e = "(" + s0u + ") >> ((" + s1u + ") & 31u)";
                else e = "asuint(asint(" + s0u + ") >> ((" + s1u + ") & 31u))";
                const bool logic_op = m.find("sh") == std::string::npos; // shifts of a lane mask have no lane form
                os << "{ uint _r = " << e << "; " << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt)
                   << " scc = " << MaskAwareSccAny(ctx, logic_op && TouchesLaneMask(ctx, ins), "_r != 0u") << "; }\n";
                handled = true;
            } else if (m == "s_bfm_b32") {
                os << "{ uint _w = (" << s0u << ") & 31u; uint _r = ((_w == 0u) ? 0u : ((1u << _w) - 1u)) << ((" << s1u << ") & 31u); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt) << " }\n";
                handled = true;
            } else if (m == "s_absdiff_i32") {
                os << "{ uint _ad = (" << s0u << ") - (" << s1u << "); if (asint(_ad) < 0) _ad = 0u - _ad; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_ad", dt) << " scc = (_ad != 0u) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_pack_ll_b32_b16" || m == "s_pack_lh_b32_b16" || m == "s_pack_hh_b32_b16") {
                const std::string lo = (m == "s_pack_hh_b32_b16") ? "((" + s0u + ") >> 16)" : "((" + s0u + ") & 0xFFFFu)";
                const std::string hi = (m == "s_pack_ll_b32_b16") ? "(((" + s1u + ") & 0xFFFFu) << 16)" : "((" + s1u + ") & 0xFFFF0000u)";
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "(" + hi + " | " + lo + ")", dt) << "\n";
                handled = true;
            } else if (m == "s_mul_i32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(asint(" + s0u + ") * asint(" + s1u + "))", dt) << "\n";
                handled = true;
            } else if (m == "s_mul_hi_u32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "uint((uint64_t(" + s0u + ") * uint64_t(" + s1u + ")) >> 32)", dt) << "\n";
                handled = true;
            } else if (m == "s_mul_hi_i32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(int((int64_t(asint(" + s0u + ")) * int64_t(asint(" + s1u + "))) >> 32))", dt) << "\n";
                handled = true;
            } else if (m == "s_bfe_u32" || m == "s_bfe_i32") {
                const char* fn = (m == "s_bfe_i32") ? "Rdna2_BfeI32" : "Rdna2_BfeU32";
                os << "{ uint _b = (" << s1u << "); uint _r = " << fn << "(" << s0u << ", _b & 31u, (_b >> 16) & 0x7Fu); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "_r", dt) << " scc = (_r != 0u) ? 1u : 0u; }\n";
                handled = true;
            } else if (m.rfind("s_lshl", 0) == 0 && m.find("_add_u32") != std::string::npos) {
                const unsigned sh = static_cast<unsigned>(m[6] - '0');
                os << "{ uint64_t _sum = uint64_t((" << s0u << ") << " << sh << "u) + uint64_t(" << s1u << "); "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "uint(_sum)", dt) << " scc = ((_sum >> 32) != 0u) ? 1u : 0u; }\n";
                handled = true;
            }
            break;
        }

        case InstEncoding::Sopk: {
            const std::string cur = EmitOperandAsU32(ctx, ins, ins.dst, dt);
            const std::string is_str = std::to_string(ins.simm16);
            const std::string iu_str = std::to_string(ins.uimm16) + "u";
            if (m == "s_movk_i32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint((int)" + is_str + ")", dt) << "\n";
                handled = true;
            } else if (m == "s_cmovk_i32") {
                os << "if (scc != 0u) { " << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint((int)" + is_str + ")", dt) << " }\n";
                handled = true;
            } else if (m == "s_addk_i32") {
                os << "{ int _a = asint(" << cur << "), _b = " << is_str << ", _r = _a + _b; "
                   << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(_r)", dt)
                   << " scc = (((_a ^ _r) & (_b ^ _r)) < 0) ? 1u : 0u; }\n";
                handled = true;
            } else if (m == "s_mulk_i32") {
                os << EmitScalarAssignU32(ctx, ins, ins.dst, "asuint(asint(" + cur + ") * " + is_str + ")", dt) << "\n";
                handled = true;
            } else if (m.rfind("s_cmpk_", 0) == 0) {
                const std::string kc = ctx.scc_live ? GuestMaskOperand(ctx, ins, kMaskDstRead, cur) : cur; // A42-05/07
                std::string cmp = "false";
                if (m == "s_cmpk_eq_i32") cmp = "asint(" + kc + ") == " + is_str;
                else if (m == "s_cmpk_lg_i32") cmp = "asint(" + kc + ") != " + is_str;
                else if (m == "s_cmpk_gt_i32") cmp = "asint(" + kc + ") > " + is_str;
                else if (m == "s_cmpk_ge_i32") cmp = "asint(" + kc + ") >= " + is_str;
                else if (m == "s_cmpk_lt_i32") cmp = "asint(" + kc + ") < " + is_str;
                else if (m == "s_cmpk_le_i32") cmp = "asint(" + kc + ") <= " + is_str;
                else if (m == "s_cmpk_eq_u32") cmp = "(" + kc + ") == " + iu_str;
                else if (m == "s_cmpk_lg_u32") cmp = "(" + kc + ") != " + iu_str;
                else if (m == "s_cmpk_gt_u32") cmp = "(" + kc + ") > " + iu_str;
                else if (m == "s_cmpk_ge_u32") cmp = "(" + kc + ") >= " + iu_str;
                else if (m == "s_cmpk_lt_u32") cmp = "(" + kc + ") < " + iu_str;
                else if (m == "s_cmpk_le_u32") cmp = "(" + kc + ") <= " + iu_str;
                os << "scc = (" << cmp << ") ? 1u : 0u;\n";
                handled = true;
            } else if (m == "s_waitcnt_vscnt") {
                handled = true;
            } else if (m == "s_setreg_imm32_b32" || m == "s_setreg_b32") {
                // PKT-33 (RA S-07): hwreg(id, offset, size) in SIMM16. MODE is kept in _xsx_mode (its rounding bits
                // steer the half-precision results). FLAT_SCR_LO/HI set the base of flat accesses to the private
                // aperture, which no translated access uses. Any other register is refused with a report.
                const std::uint32_t hid = ins.uimm16 & 0x3Fu;
                const std::uint32_t off = (ins.uimm16 >> 6) & 0x1Fu;
                const std::uint32_t sz = ((ins.uimm16 >> 11) & 0x1Fu) + 1u;
                const std::uint32_t field = (sz >= 32u) ? 0xFFFFFFFFu : ((1u << sz) - 1u);
                const std::string value = (m == "s_setreg_imm32_b32")
                    ? (std::to_string(ins.src0.literal_u32) + "u")
                    : EmitOperandAsU32(ctx, ins, ins.dst, dt);
                if (hid == 1u) {
                    char mask[16]{};
                    std::snprintf(mask, sizeof(mask), "0x%08Xu", (field << off));
                    os << "_xsx_mode[0] = (_xsx_mode[0] & ~" << mask << ") | (((" << value << ") << " << off << "u) & " << mask << ");\n";
                } else if (hid != 20u && hid != 21u) {
                    dt.Drop(ins, "s_setreg of a hardware register without translation");
                }
                handled = true;
            } else if (m == "s_getreg_b32") {
                const std::uint32_t hid = ins.uimm16 & 0x3Fu;
                const std::uint32_t off = (ins.uimm16 >> 6) & 0x1Fu;
                const std::uint32_t sz = ((ins.uimm16 >> 11) & 0x1Fu) + 1u;
                const std::uint32_t field = (sz >= 32u) ? 0xFFFFFFFFu : ((1u << sz) - 1u);
                if (hid == 1u) {
                    os << EmitScalarAssignU32(ctx, ins, ins.dst, "((_xsx_mode[0] >> " + std::to_string(off) + "u) & " +
                                              std::to_string(field) + "u)", dt) << "\n";
                } else {
                    dt.Drop(ins, "s_getreg of a hardware register without translation");
                }
                handled = true;
            }
            break;
        }

        case InstEncoding::Sopc: {
            // AUD-42 A42-04/A42-05: a mask operand (EXEC/VCC or a copy in SGPRs) is compared as the guest's bit
            // mask where the guest wave decides branches: s_cmp_lg s4, 0 holds for the whole wave, and
            // s_cmp_eq exec_lo, -1 in a group of 8 threads is false as on the guest (EXEC = 0xFF).
            // A42-07: an SCC nobody reads needs no guest mask.
            const std::string a = ctx.scc_live ? GuestMaskOperand(ctx, ins, kMaskSrc0, s0u) : s0u;
            const std::string b = ctx.scc_live ? GuestMaskOperand(ctx, ins, kMaskSrc1, s1u) : s1u;
            std::string cmp;
            switch (ins.opcode) {
                case 0: cmp = "asint(" + a + ") == asint(" + b + ")"; break;
                case 1: cmp = "asint(" + a + ") != asint(" + b + ")"; break;
                case 2: cmp = "asint(" + a + ") > asint(" + b + ")"; break;
                case 3: cmp = "asint(" + a + ") >= asint(" + b + ")"; break;
                case 4: cmp = "asint(" + a + ") < asint(" + b + ")"; break;
                case 5: cmp = "asint(" + a + ") <= asint(" + b + ")"; break;
                case 6: cmp = "(" + a + ") == (" + b + ")"; break;
                case 7: cmp = "(" + a + ") != (" + b + ")"; break;
                case 8: cmp = "(" + a + ") > (" + b + ")"; break;
                case 9: cmp = "(" + a + ") >= (" + b + ")"; break;
                case 10: cmp = "(" + a + ") < (" + b + ")"; break;
                case 11: cmp = "(" + a + ") <= (" + b + ")"; break;
                case 12: cmp = "((" + a + ") & (1u << ((" + b + ") & 31u))) == 0u"; break;
                case 13: cmp = "((" + a + ") & (1u << ((" + b + ") & 31u))) != 0u"; break;
                case 18:
                case 19: {
                    // A42-07: like the 32-bit forms, a dead SCC needs no mask conversion.
                    const auto pm = [&](std::uint8_t bit, const Rdna2Operand& op, int half) {
                        const std::string e = EmitPairElemU32(ctx, ins, op, half, dt);
                        return ctx.scc_live ? GuestMaskOperand(ctx, ins, bit, e, half == 1) : e;
                    };
                    const std::string lo0 = pm(kMaskSrc0, ins.src0, 0);
                    const std::string hi0 = pm(kMaskSrc0, ins.src0, 1);
                    const std::string lo1 = pm(kMaskSrc1, ins.src1, 0);
                    const std::string hi1 = pm(kMaskSrc1, ins.src1, 1);
                    cmp = ins.opcode == 18u ? "(" + lo0 + " == " + lo1 + " && " + hi0 + " == " + hi1 + ")"
                                            : "(" + lo0 + " != " + lo1 + " || " + hi0 + " != " + hi1 + ")";
                    break;
                }
                default: break;
            }
            if (!cmp.empty()) {
                os << "scc = (" << cmp << ") ? 1u : 0u;\n";
                handled = true;
            }
            break;
        }

        case InstEncoding::Smem: {
            std::uint32_t dwords = 0u;
            if (ins.opcode == 0u || ins.opcode == 8u) dwords = 1u;
            else if (ins.opcode == 1u || ins.opcode == 9u) dwords = 2u;
            else if (ins.opcode == 2u || ins.opcode == 10u) dwords = 4u;
            else if (ins.opcode == 3u || ins.opcode == 11u) dwords = 8u;
            else if (ins.opcode == 4u || ins.opcode == 12u) dwords = 16u;
            if (dwords == 0u) break;

            const std::uint32_t sdata = (ins.dst.kind == OperandKind::Sgpr && ins.dst.reg_index >= 0)
                                            ? static_cast<std::uint32_t>(ins.dst.reg_index)
                                            : ((ins.dst.kind == OperandKind::SpecialVccLo) ? 106u
                                               : ((ins.dst.kind == OperandKind::SpecialVccHi) ? 107u : 128u));
            const std::uint32_t sbase = ins.mem_srsrc;
            const std::string soff_part = (ins.smem_soffset < 108u &&
                                           (ins.smem_soffset < ctx.max_s || ins.smem_soffset >= 106u))
                                              ? (SgprName(ins.smem_soffset, ctx.max_s) + " + ")
                                              : std::string();
            auto sgpr_range_valid = [&](std::uint32_t start, std::uint32_t count) noexcept {
                if (start >= 108u || start + count > 108u) return false;
                for (std::uint32_t k = 0u; k < count; ++k) {
                    const std::uint32_t r = start + k;
                    if (r >= ctx.max_s && r != 106u && r != 107u) return false;
                }
                return true;
            };

            // 1b. Spilled User-Data Table Load via s[0:1] -> _xsx_user_spill (t997, space31)
            if (ctx.has_spilled_user_data && sbase < 128u && pre_prov.is_spilled_ptr[sbase] &&
                sgpr_range_valid(sdata, dwords)) {
                os << "{ uint _ubo = " << soff_part << ins.smem_imm_offset << "u;";
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " uint _t" << k << " = _xsx_user_spill.Load(_ubo + " << (k * 4u) << "u);";
                }
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " " << SgprName(sdata + k, ctx.max_s) << " = _t" << k << ";";
                }
                os << " }\n";
                handled = true;
                break;
            }

            // 1. s_getpc_b64 Inline-Konstantenpool-Load!
            if (ctx.has_code_pool && sbase < 128u && pre_prov.is_pc_pool[sbase] && sgpr_range_valid(sdata, dwords)) {
                // PKT-33 (RA P1-17): an access that starts outside the pool is reported. The dwords of a wide load past
                // the end of the program read 0 (the console reads the bytes behind the program there, which the
                // program does not use). Before, every index was clamped to the last pool dword without a report.
                os << "{ uint _pidx = (((" << SgprName(sbase, ctx.max_s) << " + " << soff_part << ins.smem_imm_offset
                   << "u) >> 2) - " << ctx.code_pool_base_dw << "u); if (_pidx >= " << ctx.code_pool_count
                   << "u) Rdna2_NetReport(" << ins.pc_dword << "u, "
                   << static_cast<std::uint32_t>(NetSiteKind::CodePoolOutOfRange) << "u, _pidx + " << ctx.code_pool_base_dw
                   << "u);";
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " uint _t" << k << " = (_pidx + " << k << "u < " << ctx.code_pool_count << "u) ? kCodePool[_pidx + "
                       << k << "u] : 0u;";
                }
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " " << SgprName(sdata + k, ctx.max_s) << " = _t" << k << ";";
                }
                os << " }\n";
                handled = true;
                break;
            }

            // 2. Statischer oder dynamischer Descriptor-Load aus DescriptorTable / Direkt-Heap (CBV_SRV_UAV=32B >>5, SAMPLER=16B >>4)
            const auto geo = sbase < 128u ? DescriptorSlotsOfLoad(ins.opcode, pre_prov.heap_base_kind[sbase])
                                          : DescriptorLoadSlots{};
            if (geo.slots != 0u) {
                bool all_named = ins.smem_soffset >= 106u;
                for (std::uint32_t j = 0u; j < geo.slots && all_named; ++j) {
                    const std::uint32_t d = sdata + j * geo.slot_dwords;
                    all_named = d < 128u && prov.loaded_rsrc_idx[d] >= 0;
                }
                if (all_named) {
                    handled = true;
                    break;
                }
                if (sgpr_range_valid(sdata, dwords)) {
                    // Every slot the load covers yields its descriptor index; the other dwords are 0.
                    const auto index_expr = [&](std::uint32_t j) {
                        const std::uint32_t byte = j * geo.slot_dwords * 4u + ins.smem_imm_offset;
                        std::ostringstream e;
                        if (pre_prov.table_base_sgpr[sbase] < 0) {
                            // Directly indexed heap: the base (0) and any byte offset added to it are bytes.
                            e << "((" << SgprName(sbase, ctx.max_s) << " + " << soff_part << byte << "u) >> " << geo.shift << "u)";
                        } else {
                            // Root table: the base is the table's first slot, the offset bytes into the table.
                            e << "(" << SgprName(sbase, ctx.max_s) << " + ((" << soff_part << byte << "u) >> " << geo.shift << "u))";
                        }
                        return e.str();
                    };
                    if (geo.slots == 1u) {
                        os << SgprName(sdata, ctx.max_s) << " = " << index_expr(0u) << ";\n";
                        for (std::uint32_t k = 1u; k < dwords; ++k) os << SgprName(sdata + k, ctx.max_s) << " = 0u;\n";
                    } else {
                        // Read every slot before writing: the destination may overlap the base.
                        os << "{";
                        for (std::uint32_t j = 0u; j < geo.slots; ++j) os << " uint _d" << j << " = " << index_expr(j) << ";";
                        for (std::uint32_t k = 0u; k < dwords; ++k) {
                            os << " " << SgprName(sdata + k, ctx.max_s) << " = ";
                            if (k % geo.slot_dwords == 0u) os << "_d" << (k / geo.slot_dwords) << ";";
                            else os << "0u;";
                        }
                        os << " }\n";
                    }
                    handled = true;
                    break;
                }
            }

            // 3. Bekannte CBV / Buffer-Ressource aus Provenance
            if (sbase < 128u && pre_prov.loaded_rsrc_idx[sbase] >= 0 && sgpr_range_valid(sdata, dwords)) {
                const auto& rinfo = (*ctx.decl_resources)[static_cast<std::size_t>(pre_prov.loaded_rsrc_idx[sbase])];
                if (rinfo.res_type == PsvResourceType::Cbv && !rinfo.is_root_constant) {
                    os << "{ uint _cbo = (" << soff_part << ins.smem_imm_offset << "u) >> 2;";
                    for (std::uint32_t k = 0u; k < dwords; ++k) {
                        os << " uint _t" << k << " = " << rinfo.hlsl_name << "[((_cbo + " << k
                           << "u) >> 2) & 255u][(_cbo + " << k << "u) & 3u];";
                    }
                    for (std::uint32_t k = 0u; k < dwords; ++k) {
                        os << " " << SgprName(sdata + k, ctx.max_s) << " = _t" << k << ";";
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
                if (rinfo.res_type == PsvResourceType::SrvRaw || rinfo.res_type == PsvResourceType::SrvStructured ||
                    rinfo.res_type == PsvResourceType::UavRaw || rinfo.res_type == PsvResourceType::UavStructured ||
                    rinfo.res_type == PsvResourceType::UavStructuredWithCounter) {
                    os << "{ uint _bbo = " << soff_part << ins.smem_imm_offset << "u;";
                    for (std::uint32_t k = 0u; k < dwords; ++k) {
                        os << " uint _t" << k << " = " << rinfo.hlsl_name << ".Load(_bbo + " << (k * 4u) << "u);";
                    }
                    for (std::uint32_t k = 0u; k < dwords; ++k) {
                        os << " " << SgprName(sdata + k, ctx.max_s) << " = _t" << k << ";";
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
            }

            // 4. A load whose address no provenance explains. PKT-33 (RA P0-04): a real title address (s_load: the
            // 48-bit pointer in s[sbase:sbase+1]; s_buffer_load: the base of the V# in s[sbase:sbase+3], range-checked
            // against NUM_RECORDS) is read through _xsx_va_dir, each dword on its own, an address nothing holds is
            // reported. Only a value no title buffer holds whose high dword is 0 and whose low dword is below 2 MiB
            // (the heap slots and table bases of the emulator's heap-index model; no title memory lies there) keeps
            // the heap-index model. Before, every such load indexed the heap and _xsx_raw_offsets with the low 32
            // address bits: far past both for a real address (DEC-179).
            const bool smem_buffer = ins.opcode >= 8u;
            const bool smem_va = ctx.has_fssm_va_dir && ctx.max_sm_minor >= 6u &&
                                 sgpr_range_valid(sbase, smem_buffer ? 3u : 2u) && sgpr_range_valid(sdata, dwords);
            if (smem_va) {
                const std::string site = std::to_string(ins.pc_dword) + "u";
                os << "{ uint _sl = " << SgprName(sbase, ctx.max_s) << "; uint _sh = " << SgprName(sbase + 1u, ctx.max_s)
                   << "; uint _soff = " << soff_part << ins.smem_imm_offset << "u; "
                   << "uint64_t _sva = (((uint64_t(_sh & 0xFFFFu) << 32) | uint64_t(_sl)) + uint64_t(_soff)) & ~3ULL; ";
                if (smem_buffer) {
                    os << "uint _snr = " << SgprName(sbase + 2u, ctx.max_s) << "; uint _sst = (_sh >> 16) & 0x3FFFu; "
                       << "uint _slim = (_sst == 0u) ? _snr : _snr * _sst; ";
                }
                // PKT-42 (DEC-222): the probe's resolution (no report, no side effect) also serves the whole range
                // when it lies in one page behind a direct entry: one resolver copy instead of dwords + 1 (17 for
                // s_load_dwordx16). Otherwise a real loop resolves each dword with the same reporting site, limit
                // check and zero default as before.
                os << "uint4 _sp = Rdna2_VaDirResolve(_sva, 0xFFFFFFFFu); "
                   << "bool _sidx = _sh == 0u && _sl < 0x200000u && (_sp.w & 1u) == 0u;";
                os << " uint _ts[" << dwords << "];";
                for (std::uint32_t k = 0u; k < dwords; ++k) os << " _ts[" << k << "] = 0u;";
                os << " if (!_sidx) {";
                os << " if ((_sp.w & 5u) == 1u && uint(_sva & 0xFFFFULL) <= " << (65536u - dwords * 4u) << "u) {"
                   << " ByteAddressBuffer _kb = ResourceDescriptorHeap[NonUniformResourceIndex(_sp.x)]; uint _kz = _sp.z & ~3u;";
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " ";
                    if (smem_buffer) os << "if (_soff + " << (k * 4u) << "u < _slim) ";
                    os << "_ts[" << k << "] = _kb.Load(_kz + " << (k * 4u) << "u);";
                }
                os << " } else { [loop] for (uint _k = 0u; _k < " << dwords << "u; ++_k) {";
                if (smem_buffer) os << " if (_soff + _k * 4u < _slim)";
                os << " { uint4 _kp = Rdna2_VaDirResolve(_sva + uint64_t(_k * 4u), " << site << "); "
                   << "if ((_kp.w & 1u) != 0u) { ByteAddressBuffer _kb2 = ResourceDescriptorHeap[NonUniformResourceIndex(_kp.x)]; "
                   << "_ts[_k] = _kb2.Load(_kp.z & ~3u); } } } }";
                os << " } else {";
                os << " uint _hs = Rdna2_HeapSlot(_sl, " << site << "); "
                   << (pre_prov.IsRawUav(sbase) ? "RWByteAddressBuffer " : "ByteAddressBuffer ")
                   << "_sbuf = ResourceDescriptorHeap[NonUniformResourceIndex(_hs)]; uint _bbo = _soff";
                if (ctx.container->root_abi.has_fssm_abi) os << " + _xsx_raw_offsets.Load(_hs * 4u)";
                os << ";";
                for (std::uint32_t k = 0u; k < dwords; ++k) os << " _ts[" << k << "] = _sbuf.Load(_bbo + " << (k * 4u) << "u);";
                os << " }";
                for (std::uint32_t k = 0u; k < dwords; ++k) os << " " << SgprName(sdata + k, ctx.max_s) << " = _ts[" << k << "];";
                os << " }\n";
                if (ins.opcode < 8u) dt.untracked_address_load_pcs.push_back(ins.pc_dword);
                handled = true;
            } else if (ctx.max_sm_minor >= 6u && sgpr_range_valid(sbase, 1u) && sgpr_range_valid(sdata, dwords)) {
                if (ins.opcode < 8u) dt.untracked_address_load_pcs.push_back(ins.pc_dword);
                os << "{ uint _hs = Rdna2_HeapSlot(" << SgprName(sbase, ctx.max_s) << ", " << ins.pc_dword << "u); "
                   << (pre_prov.IsRawUav(sbase) ? "RWByteAddressBuffer " : "ByteAddressBuffer ")
                   << "_sbuf = ResourceDescriptorHeap[NonUniformResourceIndex(_hs)]; uint _bbo = " << soff_part
                   << ins.smem_imm_offset << "u";
                if (ctx.container->root_abi.has_fssm_abi)
                    os << " + _xsx_raw_offsets.Load(_hs * 4u)";
                os << ";";
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " uint _t" << k << " = _sbuf.Load(_bbo + " << (k * 4u) << "u);";
                }
                for (std::uint32_t k = 0u; k < dwords; ++k) {
                    os << " " << SgprName(sdata + k, ctx.max_s) << " = _t" << k << ";";
                }
                os << " }\n";
                handled = true;
            }
            break;
        }

        case InstEncoding::Vopc: {
            const bool is_cmpx = (ins.opcode & 0x10u) != 0u;
            const bool is_16 = m.find("_f16") != std::string::npos || m.find("_i16") != std::string::npos ||
                               m.find("_u16") != std::string::npos;
            std::string f0_cmp = s0f, f1_cmp = s1f;
            if (m.find("_f16") != std::string::npos) {
                const bool hi0 = (is_vop3 && (ins.vop3_opsel & 1u) != 0u);
                const bool hi1 = (is_vop3 && (ins.vop3_opsel & 2u) != 0u);
                f0_cmp = "f16tof32((" + s0u + (hi0 ? " >> 16" : "") + ") & 0xFFFFu)";
                f1_cmp = "f16tof32((" + s1u + (hi1 ? " >> 16" : "") + ") & 0xFFFFu)";
                if (ins.src0.abs) f0_cmp = "abs(" + f0_cmp + ")";
                if (ins.src0.neg) f0_cmp = "(-(" + f0_cmp + "))";
                if (ins.src1.abs) f1_cmp = "abs(" + f1_cmp + ")";
                if (ins.src1.neg) f1_cmp = "(-(" + f1_cmp + "))";
            }
            const std::string cond = (m.find("class_f32") != std::string::npos)
                                         ? ("Rdna2_FloatClass32(" + s0f_bits + ", " + s1u + ")")
                                         : FormatVopcCondition(ins.opcode, is_16, f0_cmp, f1_cmp, s0u, s1u);
            if (ctx.is_class_c) {
                if (ctx.is_multi_vw64_sync) {
                    os << "{ uint _blo = 0u, _bhi = 0u; W64_Ballot(_w64, _w64_act ? (" << cond
                       << ") : false, exec_lo, exec_hi, _blo, _bhi); if (_w64_act) { ";
                    if (is_cmpx) {
                        os << "exec_lo = _blo; exec_hi = _bhi; } }\n";
                    } else {
                        os << EmitPairAssignU32(ctx, ins, ins.dst, "_blo", "_bhi", dt) << " } }\n";
                    }
                } else {
                    os << "{ uint _blo = 0u, _bhi = 0u; W64_Ballot(_w64, (" << cond
                       << "), exec_lo, exec_hi, _blo, _bhi); ";
                    if (is_cmpx) {
                        os << "exec_lo = _blo; exec_hi = _bhi; }\n";
                    } else {
                        os << EmitPairAssignU32(ctx, ins, ins.dst, "_blo", "_bhi", dt) << " }\n";
                    }
                }
            } else {
                const std::string lane_m = "(" + EmitLaneActiveExpr(ctx) + " && (" + cond + ")) ? 0xFFFFFFFFu : 0u";
                if (is_cmpx) {
                    if (ctx.is_wave32) os << "exec_lo = (" << lane_m << ");\n";
                    else os << "{ uint _cm = (" << lane_m << "); exec_lo = _cm; exec_hi = _cm; }\n";
                } else if (ins.dst.reg_width == 2u && !ctx.is_wave32) {
                    os << "{ uint _cm = (" << lane_m << "); "
                       << EmitPairAssignU32(ctx, ins, ins.dst, "_cm", "_cm", dt) << " }\n";
                } else {
                    os << EmitScalarAssignU32(ctx, ins, ins.dst, lane_m, dt) << "\n";
                }
            }
            handled = true;
            break;
        }

        case InstEncoding::Vop1: {
            handled = true;
            if (m == "v_nop" || m == "v_pipeflush" || m == "v_clrexcp") {
                // No-op
            } else if (m == "v_mov_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, s0u, dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_u16_f16") {
                // Truncating, saturating conversion; the 16 MSBs of the destination are preserved.
                const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                std::string hf = "f16tof32((" + s0u + ") & 0xFFFFu)";
                if (ins.src0.abs) hf = "abs(" + hf + ")";
                if (ins.src0.neg) hf = "(-(" + hf + "))";
                os << "{ float _cf = " << hf << "; uint _cu = (isnan(_cf) || _cf <= 0.0f) ? 0u : ((_cf >= 65535.0f) ? 65535u : uint(_cf)); "
                   << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + dv + " & 0xFFFF0000u) | _cu", dt) << " }\n";
            } else if (m == "v_swap_b32") {
                const std::string da = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                const std::string db = VgprName(static_cast<std::uint32_t>(ins.src0.reg_index), ctx.max_v);
                os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _sw = " << da << "; " << da << " = " << db << "; " << db << " = _sw; }\n";
            } else if (m == "v_movrels_b32") {
                const auto base_v = static_cast<std::uint32_t>(ins.src0.reg_index);
                os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ri = " << base_v << "u + m0; uint _rv = 0u;";
                for (std::uint32_t r = base_v; r < ctx.max_v; ++r) {
                    os << " if (_ri == " << r << "u) _rv = " << VgprName(r, ctx.max_v) << ";";
                }
                os << " " << VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v) << " = _rv; }\n";
            } else if (m == "v_movreld_b32") {
                const auto base_d = static_cast<std::uint32_t>(ins.dst.reg_index);
                os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _wi = " << base_d << "u + m0; uint _wv = (" << s0u << ");";
                for (std::uint32_t r = base_d; r < ctx.max_v; ++r) {
                    os << " if (_wi == " << r << "u) " << VgprName(r, ctx.max_v) << " = _wv;";
                }
                os << " }\n";
            } else if (m == "v_readfirstlane_b32") {
                // AUD-42 A42-04 (Hydrogen review): the guest reads the lowest lane active in EXEC (lane 0 if none);
                // WaveReadLaneFirst read the first lane running on the host, also one with EXEC off. The ballot half
                // of the lane, so a host wave of 64 lanes holding two guest waves answers for each.
                const std::string first_exec_lane =
                    "uint4 _rfb = WaveActiveBallot(exec_lo != 0u); uint _rfh = WaveGetLaneIndex() & 32u; "
                    "uint _rfm = (_rfh != 0u) ? _rfb.y : _rfb.x; uint _rfl = _rfh | ((_rfm != 0u) ? firstbitlow(_rfm) : 0u); ";
                if (ctx.is_class_c) {
                    if (ctx.is_multi_vw64_sync) {
                        os << "{ uint _fl = W64_Ff1_64(exec_lo, exec_hi); uint _rl = W64_ReadLaneUniform(_w64, _w64_act ? ("
                           << s0u << ") : 0u, (_w64_act && _fl != 0xFFFFFFFFu) ? _fl : 0u); if (_w64_act) { "
                           << EmitScalarAssignU32(ctx, ins, ins.dst, "_rl", dt) << " } }\n";
                    } else {
                        os << "{ uint _fl = W64_Ff1_64(exec_lo, exec_hi); "
                           << EmitScalarAssignU32(ctx, ins, ins.dst,
                                                  "W64_ReadLaneUniform(_w64, " + s0u + ", (_fl == 0xFFFFFFFFu) ? 0u : _fl)", dt)
                           << " }\n";
                    }
                } else if (ctx.stage == ShaderStage::Pixel) {
                    // PKT-38 (DEC-218): a helper lane gets the result of its quad's covered lanes; the host's
                    // wave op leaves it undefined there. A loop counter read this way (PS_BakeDecorations,
                    // s43 = v_readfirstlane v1) otherwise never reached its end in a helper lane: GPU hang.
                    os << "{ " << first_exec_lane << EmitScalarAssignU32(ctx, ins, ins.dst,
                                                                         "Rdna2_PsQuadScalar(WaveReadLaneAt(" + s0u + ", _rfl))", dt)
                       << " }\n";
                } else {
                    os << "{ " << first_exec_lane << EmitScalarAssignU32(ctx, ins, ins.dst, "WaveReadLaneAt(" + s0u + ", _rfl)", dt)
                       << " }\n";
                }
            } else if (m == "v_cvt_f32_i32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "float(asint(" + s0u + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_f32_u32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "float(" + s0u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_u32_f32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                    "(isnan(" + s0f + ") || (" + s0f + ") <= 0.0f) ? 0u : (((" + s0f + ") >= 4294967295.0f) ? 0xFFFFFFFFu : uint(" + s0f + "))",
                    dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_i32_f32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                    "isnan(" + s0f + ") ? 0u : ((( " + s0f + ") >= 2147483647.0f) ? 0x7FFFFFFFu : (((" + s0f + ") <= -2147483648.0f) ? 0x80000000u : asuint(int(" + s0f + "))))",
                    dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_f16_f32") {
                const std::string cf = (ins.omod != 0u || ins.clamp != 0u)
                                           ? ("Rdna2_OmodClamp((" + s0f + "), " + std::to_string(ins.omod) + "u, " + (ins.clamp ? "true" : "false") + ")")
                                           : s0f;
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_F32ToF16(" + cf + ") & 0xFFFFu", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_f32_f16") {
                const bool hi = (is_vop3 && (ins.vop3_opsel & 1u) != 0u);
                std::string fv = "f16tof32((" + s0u + (hi ? " >> 16" : "") + ") & 0xFFFFu)";
                if (ins.src0.abs) fv = "abs(" + fv + ")";
                if (ins.src0.neg) fv = "(-(" + fv + "))";
                os << EmitPredicatedValuAssignF32(ctx, ins, fv, dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_f32_ubyte0" || m == "v_cvt_f32_ubyte1" ||
                       m == "v_cvt_f32_ubyte2" || m == "v_cvt_f32_ubyte3") {
                const unsigned sh = static_cast<unsigned>(m.back() - '0') * 8u;
                os << EmitPredicatedValuAssignF32(ctx, ins, "float(((" + s0u + ") >> " + std::to_string(sh) + "u) & 0xFFu)", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_fract_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "frac(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_trunc_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "trunc(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_ceil_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "ceil(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_rndne_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "round(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_floor_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "floor(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_exp_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "exp2(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_log_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "log2(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_rcp_f32" || m == "v_rcp_iflag_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "(1.0f / (" + s0f + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_rsq_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "rsqrt(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_sqrt_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "sqrt(" + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_sin_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "sin(6.28318530718f * (" + s0f + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cos_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "cos(6.28318530718f * (" + s0f + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_f32_f64") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "float(" + EmitF64Expr(ctx, ins, ins.src0, dt) + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_rcp_f16" || m == "v_rsq_f16" || m == "v_sqrt_f16" || m == "v_log_f16" || m == "v_exp_f16" ||
                       m == "v_trunc_f16" || m == "v_ceil_f16" || m == "v_floor_f16" || m == "v_rndne_f16" || m == "v_fract_f16" ||
                       m == "v_sin_f16" || m == "v_cos_f16") {
                const bool s0_hi = (is_vop3 && (ins.vop3_opsel & 1u) != 0u);
                std::string hf = s0_hi ? ("f16tof32(((" + s0u + ") >> 16) & 0xFFFFu)") : ("f16tof32((" + s0u + ") & 0xFFFFu)");
                if (ins.src0.abs) hf = "abs(" + hf + ")";
                if (ins.src0.neg) hf = "(-(" + hf + "))";
                std::string opf = "(1.0f / (" + hf + "))";
                if (m == "v_rsq_f16") opf = "rsqrt(" + hf + ")";
                else if (m == "v_sqrt_f16") opf = "sqrt(" + hf + ")";
                else if (m == "v_log_f16") opf = "log2(" + hf + ")";
                else if (m == "v_exp_f16") opf = "exp2(" + hf + ")";
                else if (m == "v_trunc_f16") opf = "trunc(" + hf + ")";
                else if (m == "v_ceil_f16") opf = "ceil(" + hf + ")";
                else if (m == "v_floor_f16") opf = "floor(" + hf + ")";
                else if (m == "v_rndne_f16") opf = "round(" + hf + ")";
                else if (m == "v_fract_f16") opf = "frac(" + hf + ")";
                else if (m == "v_sin_f16") opf = "sin(6.28318530718f * (" + hf + "))";
                else if (m == "v_cos_f16") opf = "cos(6.28318530718f * (" + hf + "))";
                if (ins.omod != 0u || ins.clamp != 0u) {
                    opf = "Rdna2_OmodClamp((" + opf + "), " + std::to_string(ins.omod) + "u, " + (ins.clamp ? "true" : "false") + ")";
                }
                const std::string hval = EmitHalfPreserveMerge(ctx, ins, "Rdna2_F32ToF16(" + opf + ")", is_vop3);
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, hval, dt, dpp_extra_cond) << "\n";
            } else if (m == "v_not_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "~(" + s0u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_bfrev_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "reversebits(" + s0u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_ffbl_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") != 0u) ? firstbitlow(" + s0u + ") : 0xFFFFFFFFu", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_ffbh_i32") {
                const auto bits = "(" + s0u + " ^ uint(asint(" + s0u + ") >> 31))";
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                    bits + " ? (31u - firstbithigh(" + bits + ")) : 0xFFFFFFFFu", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_ffbh_u32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") != 0u) ? (31u - firstbithigh(" + s0u + ")) : 0xFFFFFFFFu", dt, dpp_extra_cond) << "\n";
            } else {
                handled = false;
            }
            break;
        }

        case InstEncoding::Vop2: {
            handled = true;
            if (m == "v_cndmask_b32") {
                std::string mcond;
                if (ctx.is_class_c) {
                    if (is_vop3) {
                        const std::string mlo = EmitPairElemU32(ctx, ins, ins.src2, 0, dt);
                        const std::string mhi = EmitPairElemU32(ctx, ins, ins.src2, 1, dt);
                        mcond = "W64_LaneActive(" + mlo + ", " + mhi + ", _w64.vlane)";
                    } else {
                        mcond = "W64_LaneActive(vcc_lo, vcc_hi, _w64.vlane)";
                    }
                } else {
                    mcond = is_vop3 ? ("((" + s2u + ") != 0u)") : "(vcc_lo != 0u)";
                }
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, mcond + " ? (" + s1f_bits + ") : (" + s0f_bits + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_add_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "(" + s0f + " + " + s1f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_sub_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "(" + s0f + " - " + s1f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_subrev_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "(" + s1f + " - " + s0f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_mul_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "(" + s0f + " * " + s1f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_mul_legacy_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "((" + s0f + " == 0.0f || " + s1f + " == 0.0f) ? 0.0f : (" + s0f + " * " + s1f + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_min_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "min(" + s0f + ", " + s1f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_max_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "max(" + s0f + ", " + s1f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_add_f16" || m == "v_sub_f16" || m == "v_subrev_f16" ||
                       m == "v_mul_f16" || m == "v_max_f16" || m == "v_min_f16" || m == "v_fmac_f16") {
                auto f16_src = [&](const std::string& su, const Rdna2Operand& op, int k) {
                    const bool hi = (is_vop3 && ((ins.vop3_opsel >> k) & 1u) != 0u);
                    std::string e = "f16tof32((" + su + (hi ? " >> 16" : "") + ") & 0xFFFFu)";
                    if (op.abs) e = "abs(" + e + ")";
                    if (op.neg) e = "(-(" + e + "))";
                    return e;
                };
                const std::string h0 = f16_src(s0u, ins.src0, 0);
                const std::string h1 = f16_src(s1u, ins.src1, 1);
                std::string hr;
                if (m == "v_add_f16") hr = "(" + h0 + " + " + h1 + ")";
                else if (m == "v_sub_f16") hr = "(" + h0 + " - " + h1 + ")";
                else if (m == "v_subrev_f16") hr = "(" + h1 + " - " + h0 + ")";
                else if (m == "v_mul_f16") hr = "(" + h0 + " * " + h1 + ")";
                else if (m == "v_max_f16") hr = "max(" + h0 + ", " + h1 + ")";
                else if (m == "v_min_f16") hr = "min(" + h0 + ", " + h1 + ")";
                else {
                    const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                    hr = "mad(" + h0 + ", " + h1 + ", f16tof32(" + dv + " & 0xFFFFu))";
                }
                if (ins.clamp) hr = "saturate(" + hr + ")";
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_F32ToF16(" + hr + ") & 0xFFFFu", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_pk_fmac_f16") {
                const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                os << "{ float _r0 = mad(f16tof32((" << s0u << ") & 0xFFFFu), f16tof32((" << s1u << ") & 0xFFFFu), f16tof32(" << dv << " & 0xFFFFu)); "
                   << "float _r1 = mad(f16tof32((" << s0u << ") >> 16), f16tof32((" << s1u << ") >> 16), f16tof32(" << dv << " >> 16)); "
                   << dv << " = (" << EmitLaneActiveExpr(ctx) << ") ? ((Rdna2_F32ToF16(_r0) & 0xFFFFu) | ((Rdna2_F32ToF16(_r1) & 0xFFFFu) << 16)) : " << dv << "; }\n";
            } else if (m == "v_min_i32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(min(asint(" + s0u + "), asint(" + s1u + ")))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_max_i32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(max(asint(" + s0u + "), asint(" + s1u + ")))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_min_u32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "min(" + s0u + ", " + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_max_u32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "max(" + s0u + ", " + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_lshrrev_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s1u + ") >> ((" + s0u + ") & 31u)", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_ashrrev_i32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(asint(" + s1u + ") >> ((" + s0u + ") & 31u))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_lshlrev_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s1u + ") << ((" + s0u + ") & 31u)", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_and_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") & (" + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_or_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") | (" + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_xor_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") ^ (" + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_xnor_b32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "~((" + s0u + ") ^ (" + s1u + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_add_nc_u32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") + (" + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_sub_nc_u32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") - (" + s1u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_subrev_nc_u32") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s1u + ") - (" + s0u + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_mul_u32_u24") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") & 0xFFFFFFu) * ((" + s1u + ") & 0xFFFFFFu)", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_mul_hi_u32_u24") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "uint((uint64_t((" + s0u + ") & 0xFFFFFFu) * uint64_t((" + s1u + ") & 0xFFFFFFu)) >> 32)", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_mul_i32_i24") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint((asint((" + s0u + ") << 8) >> 8) * (asint((" + s1u + ") << 8) >> 8))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_cvt_pkrtz_f16_f32") {
                // PKT-33: V_CVT_PKRTZ rounds toward zero whatever MODE says (before: nearest even).
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_F32ToF16Rm(" + s0f + ", 3u) | (Rdna2_F32ToF16Rm(" + s1f + ", 3u) << 16)", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_dot4c_i32_i8") {
                const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_Dot4I8(" + s0u + ", " + s1u + ", " + dv + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_fmac_f32" || m == "v_mac_f32") {
                const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                os << EmitPredicatedValuAssignF32(ctx, ins, "mad(" + s0f + ", " + s1f + ", asfloat(" + dv + "))", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_fmamk_f32" || m == "v_madmk_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "mad(" + s0f + ", " + s2f + ", " + s1f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_fmaak_f32" || m == "v_madak_f32") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "mad(" + s0f + ", " + s1f + ", " + s2f + ")", dt, dpp_extra_cond) << "\n";
            } else if (m == "v_add_co_ci_u32" || m == "v_sub_co_ci_u32" || m == "v_subrev_co_ci_u32") {
                std::string cin = "(vcc_lo != 0u) ? 1u : 0u";
                if (ctx.is_class_c) {
                    if (is_vop3) {
                        cin = "W64_LaneActive(" + EmitPairElemU32(ctx, ins, ins.src2, 0, dt) + ", " +
                              EmitPairElemU32(ctx, ins, ins.src2, 1, dt) + ", _w64.vlane) ? 1u : 0u";
                    } else {
                        cin = "W64_LaneActive(vcc_lo, vcc_hi, _w64.vlane) ? 1u : 0u";
                    }
                } else if (is_vop3) {
                    cin = "((" + s2u + ") != 0u) ? 1u : 0u";
                }
                const Rdna2Operand co_dst = (is_vop3 && ins.is_vop3b)
                                                ? ins.sdst
                                                : Rdna2Operand{OperandKind::SpecialVccLo, 106, 0u, false, false, false, ctx.is_wave32 ? 1u : 2u};
                if (m == "v_add_co_ci_u32") {
                    os << "{ uint64_t _sum = uint64_t(" << s0u << ") + uint64_t(" << s1u << ") + uint64_t(" << cin << "); "
                       << "bool _co = ((_sum >> 32) != 0u); "
                       << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "uint(_sum)", dt, dpp_extra_cond) << " ";
                } else {
                    const std::string& lhs = (m == "v_sub_co_ci_u32") ? s0u : s1u;
                    const std::string& rhs = (m == "v_sub_co_ci_u32") ? s1u : s0u;
                    os << "{ uint64_t _a = uint64_t(" << lhs << "); uint64_t _b = uint64_t(" << rhs << ") + uint64_t(" << cin << "); "
                       << "bool _co = (_a < _b); uint _res = uint(_a - _b); "
                       << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "_res", dt, dpp_extra_cond) << " ";
                }
                if (ctx.is_multi_vw64_sync) {
                    os << "uint _clo = 0u, _chi = 0u; W64_Ballot(_w64, _w64_act && _co, exec_lo, exec_hi, _clo, _chi); "
                       << "if (_w64_act) { " << EmitPairAssignU32(ctx, ins, co_dst, "_clo", "_chi", dt) << " } }\n";
                } else if (ctx.is_class_c) {
                    os << "uint _clo = 0u, _chi = 0u; W64_Ballot(_w64, _co, exec_lo, exec_hi, _clo, _chi); "
                       << EmitPairAssignU32(ctx, ins, co_dst, "_clo", "_chi", dt) << " }\n";
                } else if (co_dst.reg_width == 2u && !ctx.is_wave32) {
                    os << "uint _cm = (" << EmitLaneActiveExpr(ctx) << " && _co) ? 0xFFFFFFFFu : 0u; "
                       << EmitPairAssignU32(ctx, ins, co_dst, "_cm", "_cm", dt) << " }\n";
                } else {
                    os << EmitScalarAssignU32(ctx, ins, co_dst, "(" + EmitLaneActiveExpr(ctx) + " && _co) ? 0xFFFFFFFFu : 0u", dt) << " }\n";
                }
            } else {
                handled = false;
            }
            break;
        }

        case InstEncoding::Vop3: {
            if (ins.IsHalfInterpolation()) {
                handled = EmitHalfInterpolation(os, ctx, ins, s1f, s2u, dt);
            } else if (ins.opcode < 256u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vopc;
                SgprProvenance dummy_p = pre_prov;
                handled = EmitInstructionHlsl(os, ctx, sub, dummy_p, lds_dirty_since_sync, dt, inside_varying, true);
            } else if (ins.opcode >= 256u && ins.opcode < 320u &&
                       (!ins.is_vop3b || m == "v_add_co_ci_u32" || m == "v_sub_co_ci_u32" || m == "v_subrev_co_ci_u32")) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vop2;
                SgprProvenance dummy_p = pre_prov;
                handled = EmitInstructionHlsl(os, ctx, sub, dummy_p, lds_dirty_since_sync, dt, inside_varying, true);
            } else if (ins.opcode >= 384u && ins.opcode < 512u) {
                Rdna2Instruction sub = ins;
                sub.encoding = InstEncoding::Vop1;
                SgprProvenance dummy_p = pre_prov;
                handled = EmitInstructionHlsl(os, ctx, sub, dummy_p, lds_dirty_since_sync, dt, inside_varying, true);
            } else {
                handled = true;
                if (m == "v_fma_f32" || m == "v_mad_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "mad(" + s0f + ", " + s1f + ", " + s2f + ")", dt) << "\n";
                } else if (m == "v_fma_legacy_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "((" + s0f + " == 0.0f || " + s1f + " == 0.0f) ? (" + s2f + ") : mad(" + s0f + ", " + s1f + ", " + s2f + "))", dt) << "\n";
                } else if (m == "v_fma_f16") {
                    auto f16s = [&](const std::string& su, const Rdna2Operand& op, int k) {
                        const bool hi = ((ins.vop3_opsel >> k) & 1u) != 0u;
                        std::string e = "f16tof32((" + su + (hi ? " >> 16" : "") + ") & 0xFFFFu)";
                        if (op.abs) e = "abs(" + e + ")";
                        if (op.neg) e = "(-(" + e + "))";
                        return e;
                    };
                    std::string r = "mad(" + f16s(s0u, ins.src0, 0) + ", " + f16s(s1u, ins.src1, 1) + ", " + f16s(s2u, ins.src2, 2) + ")";
                    if (ins.clamp) r = "saturate(" + r + ")";
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_F32ToF16(" + r + ") & 0xFFFFu", dt) << "\n";
                } else if (m == "v_mad_u32_u24") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(((" + s0u + ") & 0xFFFFFFu) * ((" + s1u + ") & 0xFFFFFFu) + (" + s2u + "))", dt) << "\n";
                } else if (m == "v_mad_i32_i24") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint((asint((" + s0u + ") << 8) >> 8) * (asint((" + s1u + ") << 8) >> 8) + asint(" + s2u + "))", dt) << "\n";
                } else if (m == "v_mul_lo_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") * (" + s1u + ")", dt) << "\n";
                } else if (m == "v_mul_hi_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "uint((uint64_t(" + s0u + ") * uint64_t(" + s1u + ")) >> 32)", dt) << "\n";
                } else if (m == "v_mul_hi_i32") {
                    const auto product = "int64_t(asint(" + s0u + ")) * int64_t(asint(" + s1u + "))";
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(int((" + product + ") >> 32))", dt) << "\n";
                } else if (m == "v_lshrrev_b16") {
                    const auto count = (ins.vop3_opsel & 1u) ? "((" + s0u + ") >> 16)" : "(" + s0u + ")";
                    const auto source = (ins.vop3_opsel & 2u) ? "((" + s1u + ") >> 16)" : "((" + s1u + ") & 0xffffu)";
                    const auto half = "(" + source + " >> (" + count + " & 15u))";
                    const auto previous = VgprName(static_cast<UINT>(ins.dst.reg_index), ctx.max_v);
                    const auto merged = (ins.vop3_opsel & 8u) ? "(" + previous + " & 0xffffu) | (" + half + " << 16)"
                                                               : "(" + previous + " & 0xffff0000u) | " + half;
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, merged, dt) << "\n";
                } else if (m == "v_mad_u32_u16") {
                    const std::string a16 = (ins.vop3_opsel & 1u) ? "((" + s0u + ") >> 16)" : "((" + s0u + ") & 0xFFFFu)";
                    const std::string b16 = (ins.vop3_opsel & 2u) ? "((" + s1u + ") >> 16)" : "((" + s1u + ") & 0xFFFFu)";
                    const std::string sum = "(uint64_t(" + a16 + " * " + b16 + ") + uint64_t(" + s2u + "))";
                    const std::string res = ins.clamp ? "uint(min(" + sum + ", uint64_t(0xFFFFFFFFu)))" : "uint(" + sum + ")";
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, res, dt) << "\n";
                } else if (m == "v_xor3_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") ^ (" + s1u + ") ^ (" + s2u + ")", dt) << "\n";
                } else if (m == "v_ldexp_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "asfloat(Rdna2_LdexpF32(asuint(" + s0f + "), asint(" + s1u + ")))", dt) << "\n";
                } else if (m == "v_permlane16_b32") {
                    // Gather within each row of 16 lanes; an inactive source lane reads 0 unless FI (OP_SEL[0]).
                    const bool fetch_inactive = (ins.vop3_opsel & 1u) != 0u;
                    os << "{ uint _pl = WaveGetLaneIndex(); uint _pi = _pl & 15u; "
                       << "uint _ps = (_pi < 8u) ? (((" << s1u << ") >> (_pi * 4u)) & 15u) : (((" << s2u << ") >> ((_pi - 8u) * 4u)) & 15u); "
                       << "uint _psrc = (_pl & ~15u) | _ps; uint _pv = WaveReadLaneAt(" << s0u << ", _psrc); "
                       << "bool _pa = WaveReadLaneAt((" << EmitLaneActiveExpr(ctx) << ") ? 1u : 0u, _psrc) != 0u; "
                       << "uint _pr = " << (fetch_inactive ? "_pv" : "(_pa ? _pv : 0u)") << "; "
                       << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "_pr", dt) << " }\n";
                } else if (m == "v_add3_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") + (" + s1u + ") + (" + s2u + ")", dt) << "\n";
                } else if (m == "v_or3_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") | (" + s1u + ") | (" + s2u + ")", dt) << "\n";
                } else if (m == "v_and_or_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") & (" + s1u + ")) | (" + s2u + ")", dt) << "\n";
                } else if (m == "v_xad_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") ^ (" + s1u + ")) + (" + s2u + ")", dt) << "\n";
                } else if (m == "v_lshl_add_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") << ((" + s1u + ") & 31u)) + (" + s2u + ")", dt) << "\n";
                } else if (m == "v_add_lshl_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") + (" + s1u + ")) << ((" + s2u + ") & 31u)", dt) << "\n";
                } else if (m == "v_lshl_or_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") << ((" + s1u + ") & 31u)) | (" + s2u + ")", dt) << "\n";
                } else if (m == "v_alignbyte_b32") {
                    const auto byte = "((" + s2u + ") & 31u)";
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, byte + " < 8u ? uint(((uint64_t(" + s0u +
                        ") << 32) | uint64_t(" + s1u + ")) >> (8u * " + byte + ")) : 0u", dt) << "\n";
                } else if (m == "v_bfm_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                        "((1u << ((" + s0u + ") & 31u)) - 1u) << ((" + s1u + ") & 31u)", dt) << "\n";
                } else if (m == "v_alignbit_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "uint(((uint64_t(" + s0u + ") << 32) | uint64_t(" + s1u + ")) >> ((" + s2u + ") & 31u))", dt) << "\n";
                } else if (m == "v_bcnt_u32_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "countbits(" + s0u + ") + (" + s1u + ")", dt) << "\n";
                } else if (m == "v_mbcnt_lo_u32_b32") {
                    if (ctx.stage == ShaderStage::Mesh && !ctx.is_wave32) {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                            "countbits((" + s0u + ") & ((gidx & 32u) != 0u ? 0xffffffffu : ((1u << (gidx & 31u)) - 1u))) + (" + s1u + ")", dt) << "\n";
                    } else if (ctx.is_class_c) {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "W64_MbcntLo(_w64, " + s0u + ", " + s1u + ")", dt) << "\n";
                    } else {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "countbits((" + s0u + ") & ((WaveGetLaneIndex() == 0u) ? 0u : ((1u << (WaveGetLaneIndex() & 31u)) - 1u))) + (" + s1u + ")", dt) << "\n";
                    }
                } else if (m == "v_mbcnt_hi_u32_b32") {
                    if (ctx.stage == ShaderStage::Mesh && !ctx.is_wave32) {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                            "((gidx & 32u) != 0u ? countbits((" + s0u + ") & ((1u << (gidx & 31u)) - 1u)) : 0u) + (" + s1u + ")", dt) << "\n";
                    } else if (ctx.is_class_c) {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "W64_MbcntHi(_w64, " + s0u + ", " + s1u + ")", dt) << "\n";
                    } else {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, s1u, dt) << "\n";
                    }
                } else if (m == "v_readlane_b32") {
                    if (ctx.is_class_c) {
                        if (ctx.is_multi_vw64_sync) {
                            os << "{ uint _rl = W64_ReadLaneUniform(_w64, _w64_act ? (" << s0u << ") : 0u, _w64_act ? ("
                               << s1u << ") : 0u); if (_w64_act) { "
                               << EmitScalarAssignU32(ctx, ins, ins.dst, "_rl", dt) << " } }\n";
                        } else {
                            os << EmitScalarAssignU32(ctx, ins, ins.dst, "W64_ReadLaneUniform(_w64, " + s0u + ", " + s1u + ")", dt) << "\n";
                        }
                    } else {
                        os << EmitScalarAssignU32(ctx, ins, ins.dst, "WaveReadLaneAt(" + s0u + ", (" + s1u + ") & 31u)", dt) << "\n";
                    }
                } else if (m == "v_writelane_b32") {
                    const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                    const std::string lane_expr = ctx.is_class_c ? "_w64.vlane" : "(WaveGetLaneIndex() & 31u)";
                    const unsigned lmask = ctx.is_class_c ? 63u : 31u;
                    os << "if (" << lane_expr << " == ((" << s1u << ") & " << lmask << "u)) { " << dv << " = (" << s0u << "); }\n";
                } else if (m == "v_permlanex16_b32") {
                    // AUD-42 A42-03: cross-lane read outside the EXEC-predicated write (see the DPP8 source above).
                    os << "{ uint _plx = Rdna2_PermLaneX16(" << s0f_bits << ", " << s1u << ", " << s2u << "); "
                       << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "_plx", dt) << " }\n";
                } else if (m == "v_bfe_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_BfeU32(" + s0u + ", " + s1u + ", (" + s2u + ") & 31u)", dt) << "\n";
                } else if (m == "v_bfe_i32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_BfeI32(" + s0u + ", " + s1u + ", (" + s2u + ") & 31u)", dt) << "\n";
                } else if (m == "v_bfi_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "((" + s0u + ") & (" + s1u + ")) | (~(" + s0u + ") & (" + s2u + "))", dt) << "\n";
                } else if (m == "v_med3_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "max(min(" + s0f + ", " + s1f + "), min(max(" + s0f + ", " + s1f + "), " + s2f + "))", dt) << "\n";
                } else if (m == "v_med3_i32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(max(min(asint(" + s0u + "), asint(" + s1u + ")), min(max(asint(" + s0u + "), asint(" + s1u + ")), asint(" + s2u + "))))", dt) << "\n";
                } else if (m == "v_med3_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "max(min(" + s0u + ", " + s1u + "), min(max(" + s0u + ", " + s1u + "), " + s2u + "))", dt) << "\n";
                } else if (m == "v_min3_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "min(" + s0f + ", min(" + s1f + ", " + s2f + "))", dt) << "\n";
                } else if (m == "v_max3_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "max(" + s0f + ", max(" + s1f + ", " + s2f + "))", dt) << "\n";
                } else if (m == "v_min3_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "min(" + s0u + ", min(" + s1u + ", " + s2u + "))", dt) << "\n";
                } else if (m == "v_max3_u32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "max(" + s0u + ", max(" + s1u + ", " + s2u + "))", dt) << "\n";
                } else if (m == "v_cubeid_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "Rdna2_CubeId(" + s0f + ", " + s1f + ", " + s2f + ")", dt) << "\n";
                } else if (m == "v_cubesc_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "Rdna2_CubeSc(" + s0f + ", " + s1f + ", " + s2f + ")", dt) << "\n";
                } else if (m == "v_cubetc_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "Rdna2_CubeTc(" + s0f + ", " + s1f + ", " + s2f + ")", dt) << "\n";
                } else if (m == "v_cubema_f32") {
                    os << EmitPredicatedValuAssignF32(ctx, ins, "Rdna2_CubeMa(" + s0f + ", " + s1f + ", " + s2f + ")", dt) << "\n";
                } else if (m == "v_cvt_pk_u8_f32") {
                    os << "{ float _fv = (" << s0f << "); uint _u8 = (isnan(_fv) || _fv <= 0.0f) ? 0u : ((_fv >= 255.0f) ? 255u : uint(_fv)); "
                       << "uint _sh = ((" << s1u << ") & 3u) * 8u; uint _pk = ((" << s2u << ") & ~(0xFFu << _sh)) | ((_u8 & 0xFFu) << _sh); "
                       << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "_pk", dt) << " }\n";
                } else if (m == "v_pack_b32_f16") {
                    std::string lo = ((ins.vop3_opsel & 1u) != 0u) ? ("((" + s0u + " >> 16) & 0xFFFFu)") : ("(" + s0u + " & 0xFFFFu)");
                    std::string hi = ((ins.vop3_opsel & 2u) != 0u) ? ("((" + s1u + " >> 16) & 0xFFFFu)") : ("(" + s1u + " & 0xFFFFu)");
                    if (ins.src0.abs) lo = "(" + lo + " & 0x7FFFu)";
                    if (ins.src0.neg) lo = "(" + lo + " ^ 0x8000u)";
                    if (ins.src1.abs) hi = "(" + hi + " & 0x7FFFu)";
                    if (ins.src1.neg) hi = "(" + hi + " ^ 0x8000u)";
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + lo + ") | ((" + hi + ") << 16)", dt) << "\n";
                } else if (m == "v_perm_b32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_PermB32(" + s0u + ", " + s1u + ", " + s2u + ")", dt) << "\n";
                } else if (m == "v_add_co_u32" || m == "v_sub_co_u32" || m == "v_subrev_co_u32") {
                    if (m == "v_add_co_u32") {
                        os << "{ uint64_t _sum = uint64_t(" << s0u << ") + uint64_t(" << s1u << "); bool _co = ((_sum >> 32) != 0u); "
                           << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "uint(_sum)", dt) << " ";
                    } else {
                        // VCC carries the unsigned borrow: S1 > S0 (SUB) or S0 > S1 (SUBREV).
                        const std::string lhs = (m == "v_sub_co_u32") ? s0u : s1u;
                        const std::string rhs = (m == "v_sub_co_u32") ? s1u : s0u;
                        os << "{ uint _sa = (" << lhs << "); uint _sb = (" << rhs << "); bool _co = (_sb > _sa); "
                           << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "_sa - _sb", dt) << " ";
                    }
                    if (ctx.is_multi_vw64_sync) {
                        os << "uint _clo = 0u, _chi = 0u; W64_Ballot(_w64, _w64_act && _co, exec_lo, exec_hi, _clo, _chi); "
                           << "if (_w64_act) { " << EmitPairAssignU32(ctx, ins, ins.sdst, "_clo", "_chi", dt) << " } }\n";
                    } else if (ctx.is_class_c) {
                        os << "uint _clo = 0u, _chi = 0u; W64_Ballot(_w64, _co, exec_lo, exec_hi, _clo, _chi); "
                           << EmitPairAssignU32(ctx, ins, ins.sdst, "_clo", "_chi", dt) << " }\n";
                    } else if (ins.sdst.reg_width == 2u && !ctx.is_wave32) {
                        os << "uint _cm = (" << EmitLaneActiveExpr(ctx) << " && _co) ? 0xFFFFFFFFu : 0u; "
                           << EmitPairAssignU32(ctx, ins, ins.sdst, "_cm", "_cm", dt) << " }\n";
                    } else {
                        os << EmitScalarAssignU32(ctx, ins, ins.sdst, "(" + EmitLaneActiveExpr(ctx) + " && _co) ? 0xFFFFFFFFu : 0u", dt) << " }\n";
                    }
                } else if (m == "v_ashrrev_i64") {
                    std::string v_lo, v_hi;
                    if (ins.src1.kind == OperandKind::Vgpr && ins.src1.reg_index >= 0) {
                        v_lo = VgprName(static_cast<std::uint32_t>(ins.src1.reg_index), ctx.max_v);
                        v_hi = VgprName(static_cast<std::uint32_t>(ins.src1.reg_index + 1), ctx.max_v);
                    } else {
                        v_lo = EmitPairElemU32(ctx, ins, ins.src1, 0, dt);
                        v_hi = EmitPairElemU32(ctx, ins, ins.src1, 1, dt);
                    }
                    const auto di = static_cast<std::uint32_t>(ins.dst.reg_index);
                    const std::string dlo = VgprName(di, ctx.max_v);
                    const std::string dhi = VgprName(di + 1u, ctx.max_v);
                    os << "{ bool _a64a = (" << EmitLaneActiveExpr(ctx) << "); int64_t _a64 = int64_t((uint64_t(" << v_hi
                       << ") << 32) | uint64_t(" << v_lo << ")) >> ((" << s0u << ") & 63u); "
                       << dlo << " = _a64a ? uint(uint64_t(_a64)) : " << dlo << "; "
                       << dhi << " = _a64a ? uint(uint64_t(_a64) >> 32) : " << dhi << "; }\n";
                } else if (m == "v_lshlrev_b64" || m == "v_lshrrev_b64") {
                    const char* sop = (m == "v_lshlrev_b64") ? " << " : " >> ";
                    std::string v_lo, v_hi;
                    if (ins.src1.kind == OperandKind::Vgpr && ins.src1.reg_index >= 0) {
                        v_lo = VgprName(static_cast<std::uint32_t>(ins.src1.reg_index), ctx.max_v);
                        v_hi = VgprName(static_cast<std::uint32_t>(ins.src1.reg_index + 1), ctx.max_v);
                    } else {
                        v_lo = EmitPairElemU32(ctx, ins, ins.src1, 0, dt);
                        v_hi = EmitPairElemU32(ctx, ins, ins.src1, 1, dt);
                    }
                    const auto di = static_cast<std::uint32_t>(ins.dst.reg_index);
                    const std::string dlo = VgprName(di, ctx.max_v);
                    const std::string dhi = VgprName(di + 1u, ctx.max_v);
                    os << "{ bool _s64a = (" << EmitLaneActiveExpr(ctx) << "); uint64_t _v64 = ((uint64_t(" << v_hi << ") << 32) | uint64_t(" << v_lo
                       << "))" << sop << "((" << s0u << ") & 63u); " << dlo << " = _s64a ? uint(_v64) : " << dlo << "; "
                       << dhi << " = _s64a ? uint(_v64 >> 32) : " << dhi << "; }\n";
                } else if (m == "v_add_i32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") + (" + s1u + ")", dt) << "\n";
                } else if (m == "v_sub_i32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + s0u + ") - (" + s1u + ")", dt) << "\n";
                } else if (m == "v_add_u16" || m == "v_sub_u16") {
                    const std::string a16 = ((ins.vop3_opsel & 1u) != 0u) ? ("((" + s0u + " >> 16) & 0xFFFFu)") : ("(" + s0u + " & 0xFFFFu)");
                    const std::string b16 = ((ins.vop3_opsel & 2u) != 0u) ? ("((" + s1u + " >> 16) & 0xFFFFu)") : ("(" + s1u + " & 0xFFFFu)");
                    std::string expr16;
                    if (m == "v_add_u16") {
                        expr16 = ins.clamp ? ("min((" + a16 + ") + (" + b16 + "), 0xFFFFu)")
                                           : ("(((" + a16 + ") + (" + b16 + ")) & 0xFFFFu)");
                    } else {
                        expr16 = ins.clamp ? ("(((" + a16 + ") > (" + b16 + ")) ? ((" + a16 + ") - (" + b16 + ")) : 0u)")
                                           : ("(((" + a16 + ") - (" + b16 + ")) & 0xFFFFu)");
                    }
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, EmitHalfPreserveMerge(ctx, ins, expr16, true), dt) << "\n";
                } else if (m == "v_min3_f16" || m == "v_max3_f16" || m == "v_med3_f16") {
                    auto f16s = [&](const std::string& su, const Rdna2Operand& op, int k) {
                        const bool hi = ((ins.vop3_opsel >> k) & 1u) != 0u;
                        std::string e = "f16tof32((" + su + (hi ? " >> 16" : "") + ") & 0xFFFFu)";
                        if (op.abs) e = "abs(" + e + ")";
                        if (op.neg) e = "(-(" + e + "))";
                        return e;
                    };
                    const std::string f0h = f16s(s0u, ins.src0, 0);
                    const std::string f1h = f16s(s1u, ins.src1, 1);
                    const std::string f2h = f16s(s2u, ins.src2, 2);
                    std::string rf;
                    if (m == "v_min3_f16") rf = "min(" + f0h + ", min(" + f1h + ", " + f2h + "))";
                    else if (m == "v_max3_f16") rf = "max(" + f0h + ", max(" + f1h + ", " + f2h + "))";
                    else rf = "max(min(" + f0h + ", " + f1h + "), min(max(" + f0h + ", " + f1h + "), " + f2h + "))";
                    if (ins.omod != 0u || ins.clamp != 0u) {
                        rf = "Rdna2_OmodClamp((" + rf + "), " + std::to_string(ins.omod) + "u, " + (ins.clamp ? "true" : "false") + ")";
                    }
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, EmitHalfPreserveMerge(ctx, ins, "Rdna2_F32ToF16(" + rf + ")", true), dt) << "\n";
                } else if (m == "v_add_f64" || m == "v_mul_f64") {
                    if (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0 &&
                        static_cast<std::uint32_t>(ins.dst.reg_index) + 1u < ctx.max_v) {
                        const auto di = static_cast<std::uint32_t>(ins.dst.reg_index);
                        const std::string dlo = VgprName(di, ctx.max_v);
                        const std::string dhi = VgprName(di + 1u, ctx.max_v);
                        const char* opch = (m == "v_add_f64") ? " + " : " * ";
                        os << "{ bool _f64a = (" << EmitLaneActiveExpr(ctx) << "); double _dv = ("
                           << EmitF64Expr(ctx, ins, ins.src0, dt) << opch << EmitF64Expr(ctx, ins, ins.src1, dt) << "); ";
                        if (ins.omod == 1u) os << "_dv *= 2.0; ";
                        else if (ins.omod == 2u) os << "_dv *= 4.0; ";
                        else if (ins.omod == 3u) os << "_dv *= 0.5; ";
                        if (ins.clamp) os << "_dv = clamp(_dv, 0.0, 1.0); ";
                        os << "uint _dlo = 0u, _dhi = 0u; asuint(_dv, _dlo, _dhi); "
                           << dlo << " = _f64a ? _dlo : " << dlo << "; " << dhi << " = _f64a ? _dhi : " << dhi << "; }\n";
                    } else {
                        handled = false;
                    }
                } else if (m == "v_mad_u64_u32") {
                    if (ins.dst.kind == OperandKind::Vgpr && ins.dst.reg_index >= 0 &&
                        static_cast<std::uint32_t>(ins.dst.reg_index) + 1u < ctx.max_v) {
                        const auto di = static_cast<std::uint32_t>(ins.dst.reg_index);
                        const std::string dlo = VgprName(di, ctx.max_v);
                        const std::string dhi = VgprName(di + 1u, ctx.max_v);
                        const std::string c2lo = EmitPairElemU32(ctx, ins, ins.src2, 0, dt);
                        const std::string c2hi = EmitPairElemU32(ctx, ins, ins.src2, 1, dt);
                        os << "{ bool _m64a = (" << EmitLaneActiveExpr(ctx) << "); uint64_t _c64 = (uint64_t(" << c2hi << ") << 32) | uint64_t(" << c2lo
                           << "); uint64_t _res = (uint64_t(" << s0u << ") * uint64_t(" << s1u << ")) + _c64; "
                           << "bool _co = (_res < _c64); "
                           << dlo << " = _m64a ? uint(_res) : " << dlo << "; " << dhi << " = _m64a ? uint(_res >> 32) : " << dhi << "; ";
                        if (ctx.is_multi_vw64_sync) {
                            os << "uint _clo = 0u, _chi = 0u; W64_Ballot(_w64, _w64_act && _co, exec_lo, exec_hi, _clo, _chi); "
                               << "if (_w64_act) { " << EmitPairAssignU32(ctx, ins, ins.sdst, "_clo", "_chi", dt) << " } }\n";
                        } else if (ctx.is_class_c) {
                            os << "uint _clo = 0u, _chi = 0u; W64_Ballot(_w64, _co, exec_lo, exec_hi, _clo, _chi); "
                               << EmitPairAssignU32(ctx, ins, ins.sdst, "_clo", "_chi", dt) << " }\n";
                        } else if (ins.sdst.reg_width == 2u && !ctx.is_wave32) {
                            os << "uint _cm = (_m64a && _co) ? 0xFFFFFFFFu : 0u; "
                               << EmitPairAssignU32(ctx, ins, ins.sdst, "_cm", "_cm", dt) << " }\n";
                        } else {
                            os << EmitScalarAssignU32(ctx, ins, ins.sdst, "(_m64a && _co) ? 0xFFFFFFFFu : 0u", dt) << " }\n";
                        }
                    } else {
                        handled = false;
                    }
                } else {
                    handled = false;
                }
            }
            break;
        }

        case InstEncoding::Vop3p: {
            if (m == "v_fma_mix_f32" || m == "v_fma_mixlo_f16" || m == "v_fma_mixhi_f16") {
                auto mix_arg = [&](const std::string& raw_expr, const Rdna2Operand& op, int k) -> std::string {
                    std::string fe;
                    if (((ins.vop3p_opsel_hi >> k) & 1u) != 0u) {
                        const bool take_hi = ((ins.vop3p_opsel >> k) & 1u) != 0u;
                        fe = take_hi ? ("f16tof32(((" + raw_expr + ") >> 16) & 0xFFFFu)")
                                     : ("f16tof32((" + raw_expr + ") & 0xFFFFu)");
                    } else {
                        fe = "asfloat(" + raw_expr + ")";
                    }
                    if (op.abs) fe = "abs(" + fe + ")";
                    if (op.neg) fe = "(-(" + fe + "))";
                    return fe;
                };
                std::string mr = "mad(" + mix_arg(s0u, ins.src0, 0) + ", " + mix_arg(s1u, ins.src1, 1) + ", " +
                                 mix_arg(s2u, ins.src2, 2) + ")";
                if (ins.clamp) mr = "saturate(" + mr + ")";
                if (m == "v_fma_mix_f32") {
                    os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "asuint(" + mr + ")", dt) << "\n";
                } else {
                    const std::string dv = VgprName(static_cast<std::uint32_t>(ins.dst.reg_index), ctx.max_v);
                    if (m == "v_fma_mixlo_f16") {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + dv + " & 0xFFFF0000u) | (Rdna2_F32ToF16(" + mr + ") & 0xFFFFu)", dt) << "\n";
                    } else {
                        os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "(" + dv + " & 0x0000FFFFu) | ((Rdna2_F32ToF16(" + mr + ") & 0xFFFFu) << 16)", dt) << "\n";
                    }
                }
                handled = true;
                break;
            }
            if (m == "v_dot4_i32_i8") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, "Rdna2_Dot4I8(" + s0u + ", " + s1u + ", " + s2u + ")", dt) << "\n";
                handled = true;
                break;
            }
            if (m == "v_pk_add_u16" || m == "v_pk_sub_u16" || m == "v_pk_lshlrev_b16" || m == "v_pk_lshrrev_b16") {
                auto u16s = [&](const std::string& su, int k, bool hi) -> std::string {
                    const std::uint8_t sel = hi ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                    return (((sel >> k) & 1u) != 0u) ? ("((" + su + " >> 16) & 0xFFFFu)") : ("(" + su + " & 0xFFFFu)");
                };
                std::string lo, hi;
                if (m == "v_pk_add_u16" || m == "v_pk_sub_u16") {
                    const char* op = (m == "v_pk_add_u16") ? " + " : " - ";
                    lo = "((" + u16s(s0u, 0, false) + op + u16s(s1u, 1, false) + ") & 0xFFFFu)";
                    hi = "(((" + u16s(s0u, 0, true) + op + u16s(s1u, 1, true) + ") & 0xFFFFu) << 16)";
                } else {
                    const char* sop = (m == "v_pk_lshlrev_b16") ? " << " : " >> ";
                    lo = "((" + u16s(s1u, 1, false) + sop + "(" + u16s(s0u, 0, false) + " & 15u)) & 0xFFFFu)";
                    hi = "(((" + u16s(s1u, 1, true) + sop + "(" + u16s(s0u, 0, true) + " & 15u)) & 0xFFFFu) << 16)";
                }
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, lo + " | " + hi, dt) << "\n";
                handled = true;
                break;
            }

            auto unpack_half = [&](const std::string& uexpr, int arg_idx, bool hi_lane) -> std::string {
                const std::uint8_t sel_mask = hi_lane ? ins.vop3p_opsel_hi : ins.vop3p_opsel;
                const bool take_hi = ((sel_mask >> arg_idx) & 1u) != 0u;
                const bool neg = hi_lane ? (((ins.vop3p_neg_hi >> arg_idx) & 1u) != 0u)
                                         : (((ins.vop3p_neg_lo >> arg_idx) & 1u) != 0u);
                std::string h = take_hi ? ("f16tof32((" + uexpr + ") >> 16)") : ("f16tof32((" + uexpr + ") & 0xFFFFu)");
                if (neg) h = "(-(" + h + "))";
                return h;
            };
            const std::string a0 = unpack_half(s0u, 0, false);
            const std::string a1 = unpack_half(s0u, 0, true);
            const std::string b0 = unpack_half(s1u, 1, false);
            const std::string b1 = unpack_half(s1u, 1, true);
            const std::string c0 = unpack_half(s2u, 2, false);
            const std::string c1 = unpack_half(s2u, 2, true);
            if (m == "v_dot2_f32_f16") {
                os << EmitPredicatedValuAssignF32(ctx, ins, "(" + a0 + " * " + b0 + " + " + a1 + " * " + b1 + " + " + s2f + ")", dt) << "\n";
                handled = true;
                break;
            }
            std::string r0, r1;
            if (m == "v_pk_fma_f16") { r0 = "mad(" + a0 + ", " + b0 + ", " + c0 + ")"; r1 = "mad(" + a1 + ", " + b1 + ", " + c1 + ")"; }
            else if (m == "v_pk_mul_f16") { r0 = "(" + a0 + " * " + b0 + ")"; r1 = "(" + a1 + " * " + b1 + ")"; }
            else if (m == "v_pk_add_f16") { r0 = "(" + a0 + " + " + b0 + ")"; r1 = "(" + a1 + " + " + b1 + ")"; }
            else if (m == "v_pk_max_f16") { r0 = "max(" + a0 + ", " + b0 + ")"; r1 = "max(" + a1 + ", " + b1 + ")"; }
            else if (m == "v_pk_min_f16") { r0 = "min(" + a0 + ", " + b0 + ")"; r1 = "min(" + a1 + ", " + b1 + ")"; }
            if (!r0.empty()) {
                if (ins.clamp) { r0 = "saturate(" + r0 + ")"; r1 = "saturate(" + r1 + ")"; }
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst,
                    "(Rdna2_F32ToF16(" + r0 + ") & 0xFFFFu) | ((Rdna2_F32ToF16(" + r1 + ") & 0xFFFFu) << 16)", dt) << "\n";
                handled = true;
            }
            break;
        }

        case InstEncoding::Vintrp:
        case InstEncoding::Ldsdir: {
            if (ins.encoding == InstEncoding::Ldsdir && ins.mnemonic != "lds_param_load") {
                break;
            }
            static const char* const kComp[4] = {"x", "y", "z", "w"};
            std::string u32_expr = "0u";
            if (ctx.inputs) {
                const std::uint32_t attr = ins.vintrp_attr;
                const std::uint32_t target_reg =
                    (attr < ctx.ps_attr_regs.size()) ? ctx.ps_attr_regs[attr] : attr;
                const int chan = static_cast<int>(ins.vintrp_chan & 3u);
                for (std::size_t i = 0; i < ctx.inputs->size(); ++i) {
                    const auto& in_el = (*ctx.inputs)[i];
                    const std::string sem = UpperAscii(ResolveSemantic(in_el, true, ctx.stage));
                    if (sem == "SV_POSITION" || sem == "SV_ISFRONTFACE" || sem == "SV_COVERAGE") continue;
                    if (in_el.register_index == target_reg && ((in_el.mask & (1u << chan)) != 0u)) {
                        const int ch = MaskChannelCount(in_el.mask);
                        const int local_c = PopCountMaskBefore(in_el.mask, chan);
                        if (local_c < ch) {
                            const std::string comp = (ch == 1)
                                                         ? ("input.in" + std::to_string(i))
                                                         : ("input.in" + std::to_string(i) + "." + kComp[local_c]);
                            if (in_el.component_type == 1u) u32_expr = "uint(" + comp + ")";
                            else if (in_el.component_type == 2u) u32_expr = "asuint(int(" + comp + "))";
                            else u32_expr = "asuint(float(" + comp + "))";
                        }
                        break;
                    }
                }
            }
            if (m == "v_interp_p1_f32" || m == "v_interp_p2_f32" ||
                m == "v_interp_mov_f32" || m == "lds_param_load") {
                os << EmitPredicatedValuAssignU32(ctx, ins, ins.dst, u32_expr, dt) << "\n";
                handled = true;
            }
            break;
        }

        case InstEncoding::Ds: {
            if (m == "ds_swizzle_b32") {
                const std::string va = VgprName(ins.mem_vaddr, ctx.max_v);
                // AUD-42 A42-03: every lane reads its source first (all lanes take part in WaveReadLaneAt, an
                // inactive source lane delivers its VGPR as on the guest); only the write is EXEC-predicated.
                os << "{ uint _swz = Rdna2_DsSwizzle32(" << va << ", " << ins.mem_offset << "u); "
                   << EmitPredicatedValuAssignU32(ctx, ins,
                          Rdna2Operand{OperandKind::Vgpr, ins.mem_vdata, 0u, false, false, false, 1u}, "_swz", dt)
                   << " }\n";
                handled = true;
                break;
            }
            if (m == "ds_bpermute_b32") {
                const std::string va = VgprName(ins.mem_vaddr, ctx.max_v);
                const std::string d0 = VgprName(ins.ds_data0, ctx.max_v);
                const std::string vd = VgprName(ins.mem_vdata, ctx.max_v);
                const std::string act = EmitLaneActiveExpr(ctx);
                const std::string src_val = "((" + act + ") ? " + d0 + " : 0u)";
                const std::string tgt_lane = "(((" + va + ") + " + std::to_string(ins.mem_offset) + "u) >> 2)";
                if (ctx.is_class_c) {
                    os << "{ uint _bpv = W64_Bpermute(_w64, " << src_val << ", " << tgt_lane << "); "
                       << "if (" << act << ") { " << vd << " = _bpv; } }\n";
                } else {
                    os << "{ uint _bpv = WaveReadLaneAt(" << src_val << ", (" << tgt_lane << ") & 31u); "
                       << "if (" << act << ") { " << vd << " = _bpv; } }\n";
                }
                handled = true;
                break;
            }
            if (ins.ds_gds || (ctx.stage != ShaderStage::Compute && ctx.stage != ShaderStage::Mesh)) break;
            const std::string va = VgprName(ins.mem_vaddr, ctx.max_v);
            const std::string d0 = VgprName(ins.ds_data0, ctx.max_v);
            const std::string d1 = VgprName(ins.ds_data1, ctx.max_v);
            const std::string act = EmitLaneActiveExpr(ctx);
            // Guest LDS addresses map 1:1 onto g_lds. Out-of-range accesses follow the RDNA 2 ISA:
            // writes are discarded and reads return zero.
            const std::string lds_n = std::to_string(ctx.lds_dwords) + "u";
            const std::string base_idx = "((" + va + " + " + std::to_string(ins.mem_offset) + "u) >> 2)";
            const auto read_at = [&](const std::string& idx) {
                return "((" + idx + ") < " + lds_n + " ? g_lds[" + idx + "] : 0u)";
            };
            const auto write_at = [&](const std::string& idx, const std::string& value) {
                return "if ((" + idx + ") < " + lds_n + ") g_lds[" + idx + "] = " + value + ";";
            };

            const bool is_read = m.find("read") != std::string::npos;
            if (is_read && ctx.inject_lds_raw_barriers && lds_dirty_since_sync) {
                os << "GroupMemoryBarrierWithGroupSync();\n";
                lds_dirty_since_sync = false;
            }

            if (m == "ds_write_b32") {
                os << "if (" << act << ") { uint _i = " << base_idx << "; " << write_at("_i", d0) << " }\n";
                lds_dirty_since_sync = true;
                handled = true;
            } else if (m == "ds_read_b32") {
                os << "if (" << act << ") { uint _i = " << base_idx << "; " << VgprName(ins.mem_vdata, ctx.max_v)
                   << " = " << read_at("_i") << "; }\n";
                handled = true;
            } else if (m == "ds_read_u16" || m == "ds_read_i16" || m == "ds_read_u16_d16" || m == "ds_read_u16_d16_hi") {
                const std::string vd = VgprName(ins.mem_vdata, ctx.max_v);
                os << "if (" << act << ") { uint _ba = (" << va << " + " << std::to_string(ins.mem_offset)
                   << "u); uint _idx = _ba >> 2; uint _sh = (_ba & 2u) * 8u; uint _hv = (" << read_at("_idx")
                   << " >> _sh) & 0xFFFFu; ";
                if (m == "ds_read_i16") {
                    os << vd << " = asuint((asint(_hv << 16)) >> 16); }\n";
                } else if (m == "ds_read_u16_d16_hi") {
                    os << vd << " = (" << vd << " & 0xFFFFu) | (_hv << 16); }\n";
                } else if (m == "ds_read_u16_d16") {
                    os << vd << " = (" << vd << " & 0xFFFF0000u) | _hv; }\n";
                } else {
                    os << vd << " = _hv; }\n";
                }
                handled = true;
            } else if (m == "ds_write_b16" || m == "ds_write_b16_d16_hi") {
                const bool take_hi = (m == "ds_write_b16_d16_hi");
                os << "if (" << act << ") { uint _ba = (" << va << " + " << std::to_string(ins.mem_offset)
                   << "u); uint _idx = _ba >> 2; uint _sh = (_ba & 2u) * 8u; uint _hv = ((" << d0 << (take_hi ? " >> 16" : "")
                   << ") & 0xFFFFu) << _sh; uint _keep = ~(0xFFFFu << _sh); uint _dold; "
                   << "if (_idx < " << lds_n << ") { InterlockedAnd(g_lds[_idx], _keep, _dold); InterlockedOr(g_lds[_idx], _hv, _dold); } }\n";
                lds_dirty_since_sync = true;
                handled = true;
            } else if (m == "ds_write2_b32" || m == "ds_write2st64_b32" || m == "ds_write2_b64" || m == "ds_write2st64_b64") {
                // ADDR + OFFSETn * size (* 64 for the st64 forms); the b64 forms write DATA/DATA2 qwords.
                const bool qword = m.ends_with("_b64");
                const std::uint32_t unit = (qword ? 2u : 1u) * (m.find("st64") != std::string::npos ? 64u : 1u);
                os << "if (" << act << ") { uint _b = (" << va << " >> 2);";
                const std::uint32_t words = qword ? 2u : 1u;
                for (std::uint32_t k = 0u; k < words; ++k) {
                    os << " { uint _i0 = _b + " << (ins.ds_offset0 * unit + k) << "u; "
                       << write_at("_i0", VgprName(ins.ds_data0 + k, ctx.max_v)) << " }";
                    os << " { uint _i1 = _b + " << (ins.ds_offset1 * unit + k) << "u; "
                       << write_at("_i1", VgprName(ins.ds_data1 + k, ctx.max_v)) << " }";
                }
                os << " }\n";
                lds_dirty_since_sync = true;
                handled = true;
            } else if (m == "ds_read2_b32" || m == "ds_read2st64_b32") {
                const std::uint32_t mul = (m == "ds_read2st64_b32") ? 64u : 1u;
                os << "if (" << act << ") { uint _b = (" << va << " >> 2); "
                   << "uint _i0 = _b + " << (ins.ds_offset0 * mul) << "u; uint _i1 = _b + " << (ins.ds_offset1 * mul) << "u; "
                   << VgprName(ins.mem_vdata, ctx.max_v) << " = " << read_at("_i0") << "; "
                   << VgprName(ins.mem_vdata + 1u, ctx.max_v) << " = " << read_at("_i1") << "; }\n";
                handled = true;
            } else if (m == "ds_read_b64" || m == "ds_read_b96" || m == "ds_read_b128" ||
                       m == "ds_write_b64" || m == "ds_write_b96" || m == "ds_write_b128") {
                const unsigned words = m.ends_with("b128") ? 4u : (m.ends_with("b96") ? 3u : 2u);
                os << "if (" << act << ") { uint _b = " << base_idx << ";";
                for (unsigned k = 0; k < words; ++k) {
                    const std::string idx = "_b + " + std::to_string(k) + "u";
                    if (is_read) os << " " << VgprName(ins.mem_vdata + k, ctx.max_v) << " = " << read_at(idx) << ";";
                    else os << " " << write_at(idx, VgprName(ins.ds_data0 + k, ctx.max_v));
                }
                os << " }\n";
                lds_dirty_since_sync |= !is_read;
                handled = true;
            } else if (m == "ds_min_i32" || m == "ds_min_rtn_i32" || m == "ds_max_i32" || m == "ds_max_rtn_i32") {
                // Signed min/max on the uint g_lds array: compare-exchange until the value is current.
                // Each failed exchange observes a newer value; the loop is under the safety net (NetCasLoopHead).
                const bool returns = m.find("_rtn_") != std::string::npos;
                const char* fn = (m.find("_min_") != std::string::npos) ? "min" : "max";
                os << "if (" << act << ") { uint _li = " << base_idx << "; uint _orig = 0u; if (_li < " << lds_n
                   << ") { uint _cur = g_lds[_li]; " << NetCasLoopHead(ins.pc_dword, NetSiteKind::LdsMinMaxCas, false)
                   << "uint _want = asuint(" << fn << "(asint(_cur), asint(" << d0 << "))); "
                   << "if (_want == _cur) { _orig = _cur; break; } "
                   << "uint _prev = 0u; InterlockedCompareExchange(g_lds[_li], _cur, _want, _prev); "
                   << "if (_prev == _cur) { _orig = _prev; break; } _cur = _prev; } }";
                if (returns) os << " " << VgprName(ins.mem_vdata, ctx.max_v) << " = _orig;";
                os << " }\n";
                lds_dirty_since_sync = true;
                handled = true;
            } else if (m == "ds_append" || m == "ds_consume") {
                // One atomic add/sub of count_bits(EXEC) at M0[15:0] + offset for the whole wave; every
                // valid lane receives the pre-operation value.
                const bool add = (m == "ds_append");
                const std::string vd = VgprName(ins.mem_vdata, ctx.max_v);
                const std::string idx = "(((m0 & 0xFFFFu) + " + std::to_string(ins.mem_offset) + "u) >> 2)";
                if (ctx.is_class_c) {
                    const std::string guard = ctx.is_multi_vw64_sync ? "_w64_act && " : "";
                    os << "{ uint _alo = 0u, _ahi = 0u; W64_Ballot(_w64, " << (ctx.is_multi_vw64_sync ? "_w64_act" : "true")
                       << ", exec_lo, exec_hi, _alo, _ahi); uint _cnt = countbits(_alo) + countbits(_ahi); "
                       << "uint _fl = W64_Ff1_64(_alo, _ahi); uint _ai = " << idx << "; uint _old = 0u; "
                       << "if (" << guard << "_fl != 0xFFFFFFFFu && _w64.vlane == _fl && _ai < " << lds_n << ") "
                       << "InterlockedAdd(g_lds[_ai], " << (add ? "_cnt" : "0u - _cnt") << ", _old); "
                       << "uint _r = W64_ReadLaneUniform(_w64, _old, (_fl == 0xFFFFFFFFu) ? 0u : _fl); "
                       << "if (" << act << ") { " << vd << " = _r; } }\n";
                } else if (ctx.is_wave32 || ctx.split_wave_single_half) {
                    os << "{ bool _aa = " << act << "; uint _cnt = WaveActiveCountBits(_aa); uint _ai = " << idx
                       << "; uint _old = 0u; uint4 _ab = WaveActiveBallot(_aa); uint _fl = (_ab.x != 0u) ? firstbitlow(_ab.x) : 0u; "  // A42-04: no lane index 0xFFFFFFFF
                       << "if (_aa && WaveGetLaneIndex() == _fl && _ai < " << lds_n << ") InterlockedAdd(g_lds[_ai], "
                       << (add ? "_cnt" : "0u - _cnt") << ", _old); uint _r = WaveReadLaneAt(_old, _fl); "
                       << "if (_aa) { " << vd << " = _r; } }\n";
                } else {
                    dt.Drop(ins, "ds_append/ds_consume of a wave64 split into two halves needs the wave64 bridge");
                    break;
                }
                lds_dirty_since_sync = true;
                handled = true;
            } else {
                const bool returns = m.find("_rtn_") != std::string::npos;
                const bool cmp = m == "ds_cmpst_b32" || m == "ds_cmpst_rtn_b32";
                const char* op = nullptr;
                if (cmp) op = "InterlockedCompareExchange";
                else if (m == "ds_add_u32" || m == "ds_add_rtn_u32" || m == "ds_sub_u32" || m == "ds_sub_rtn_u32") op = "InterlockedAdd";
                else if (m == "ds_min_u32" || m == "ds_min_rtn_u32") op = "InterlockedMin";
                else if (m == "ds_max_u32" || m == "ds_max_rtn_u32") op = "InterlockedMax";
                else if (m == "ds_or_b32" || m == "ds_or_rtn_b32") op = "InterlockedOr";
                else if (m == "ds_and_b32" || m == "ds_and_rtn_b32") op = "InterlockedAnd";
                else if (m == "ds_xor_b32" || m == "ds_xor_rtn_b32") op = "InterlockedXor";
                else if (m == "ds_wrxchg_rtn_b32") op = "InterlockedExchange";
                if (op) {
                    os << "if (" << act << ") { uint _i = " << base_idx << "; uint _old = 0u; if (_i < " << lds_n << ") "
                       << op << "(g_lds[_i], ";
                    if (m.starts_with("ds_sub_")) os << "0u - ";
                    os << d0;
                    if (cmp) os << ", " << d1;
                    os << ", _old);";
                    if (returns) os << " " << VgprName(ins.mem_vdata, ctx.max_v) << " = _old;";
                    os << " }\n";
                    lds_dirty_since_sync = true;
                    handled = true;
                }
            }
            break;
        }

        case InstEncoding::Global: {
            const std::string va = VgprName(ins.mem_vaddr, ctx.max_v);
            const std::string vd = VgprName(ins.mem_vdata, ctx.max_v);
            const std::string b_addr = "uint(int(" + va + ") + " + std::to_string(ins.flat_offset) + ")";
            const std::uint32_t cnt = ins.mem_vdata_width;
            const bool is_load = (m.find("global_load_") == 0);
            const bool is_store = (m.find("global_store_") == 0);
            const bool is_atomic = (m.find("global_atomic_") == 0);

            if (ins.flat_saddr < 128u && pre_prov.loaded_rsrc_idx[ins.flat_saddr] >= 0) {
                const auto& rinfo = (*ctx.decl_resources)[static_cast<std::size_t>(pre_prov.loaded_rsrc_idx[ins.flat_saddr])];
                const bool is_raw_srv_or_uav =
                    (rinfo.res_type == PsvResourceType::SrvRaw || rinfo.res_type == PsvResourceType::SrvStructured ||
                     rinfo.res_type == PsvResourceType::UavRaw || rinfo.res_type == PsvResourceType::UavStructured ||
                     rinfo.res_type == PsvResourceType::UavStructuredWithCounter);
                const bool is_raw_uav =
                    (rinfo.res_type == PsvResourceType::UavRaw || rinfo.res_type == PsvResourceType::UavStructured ||
                     rinfo.res_type == PsvResourceType::UavStructuredWithCounter);

                if (is_load && rinfo.res_type == PsvResourceType::Cbv && !rinfo.is_root_constant) {
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ba = " << b_addr << "; uint _cbo = _ba >> 2;";
                    if (m == "global_load_ubyte") {
                        os << " " << vd << " = (" << rinfo.hlsl_name << "[(_cbo >> 2) & 255u][_cbo & 3u] >> ((_ba & 3u) * 8u)) & 0xFFu;";
                    } else if (m == "global_load_ushort") {
                        os << " " << vd << " = (" << rinfo.hlsl_name << "[(_cbo >> 2) & 255u][_cbo & 3u] >> ((_ba & 2u) * 8u)) & 0xFFFFu;";
                    } else {
                        for (std::uint32_t k = 0u; k < cnt; ++k) {
                            os << " " << VgprName(ins.mem_vdata + k, ctx.max_v) << " = " << rinfo.hlsl_name
                               << "[((_cbo + " << k << "u) >> 2) & 255u][(_cbo + " << k << "u) & 3u];";
                        }
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
                if (is_load && is_raw_srv_or_uav) {
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ba = " << b_addr << "; ";
                    if (m == "global_load_ubyte") {
                        os << vd << " = (" << rinfo.hlsl_name << ".Load(_ba & ~3u) >> ((_ba & 3u) * 8u)) & 0xFFu;";
                    } else if (m == "global_load_sbyte") {
                        os << vd << " = asuint((asint(" << rinfo.hlsl_name << ".Load(_ba & ~3u)) << ((3u - (_ba & 3u)) * 8u)) >> 24);";
                    } else if (m == "global_load_ushort") {
                        os << vd << " = (" << rinfo.hlsl_name << ".Load(_ba & ~3u) >> ((_ba & 2u) * 8u)) & 0xFFFFu;";
                    } else if (m == "global_load_sshort") {
                        os << vd << " = asuint((asint(" << rinfo.hlsl_name << ".Load(_ba & ~3u)) << ((2u - (_ba & 2u)) * 8u)) >> 16);";
                    } else if (cnt == 1u) {
                        os << vd << " = " << rinfo.hlsl_name << ".Load(_ba);";
                    } else if (cnt == 2u) {
                        os << "uint2 _ld = " << rinfo.hlsl_name << ".Load2(_ba); " << vd << " = _ld.x; "
                           << VgprName(ins.mem_vdata + 1u, ctx.max_v) << " = _ld.y;";
                    } else if (cnt == 3u) {
                        os << "uint3 _ld = " << rinfo.hlsl_name << ".Load3(_ba); " << vd << " = _ld.x; "
                           << VgprName(ins.mem_vdata + 1u, ctx.max_v) << " = _ld.y; "
                           << VgprName(ins.mem_vdata + 2u, ctx.max_v) << " = _ld.z;";
                    } else {
                        os << "uint4 _ld = " << rinfo.hlsl_name << ".Load4(_ba); " << vd << " = _ld.x; "
                           << VgprName(ins.mem_vdata + 1u, ctx.max_v) << " = _ld.y; "
                           << VgprName(ins.mem_vdata + 2u, ctx.max_v) << " = _ld.z; "
                           << VgprName(ins.mem_vdata + 3u, ctx.max_v) << " = _ld.w;";
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
                if (is_store && is_raw_uav) {
                    const std::uint32_t sd0 = ins.ds_data0;
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ba = " << b_addr << "; ";
                    if (cnt == 1u) {
                        os << rinfo.hlsl_name << ".Store(_ba, " << VgprName(sd0, ctx.max_v) << ");";
                    } else if (cnt == 2u) {
                        os << rinfo.hlsl_name << ".Store2(_ba, uint2(" << VgprName(sd0, ctx.max_v) << ", "
                           << VgprName(sd0 + 1u, ctx.max_v) << "));";
                    } else if (cnt == 3u) {
                        os << rinfo.hlsl_name << ".Store3(_ba, uint3(" << VgprName(sd0, ctx.max_v) << ", "
                           << VgprName(sd0 + 1u, ctx.max_v) << ", " << VgprName(sd0 + 2u, ctx.max_v) << "));";
                    } else {
                        os << rinfo.hlsl_name << ".Store4(_ba, uint4(" << VgprName(sd0, ctx.max_v) << ", "
                           << VgprName(sd0 + 1u, ctx.max_v) << ", " << VgprName(sd0 + 2u, ctx.max_v) << ", "
                           << VgprName(sd0 + 3u, ctx.max_v) << "));";
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
                if (is_atomic && is_raw_uav) {
                    handled = EmitRawIntegerAtomic(os, ctx, ins, {}, rinfo.hlsl_name, b_addr, ins.ds_data0, vd);
                    break;
                }
            }

            // PKT-33 (RA P1-17): a load reads the s_getpc constant pool only when its address comes from s_getpc_b64
            // (high dword 0x50430000, the mark that instruction writes); every other load takes the memory path below.
            // The address is the full one (SADDR + VADDR + offset). Before, every global_load_dword/ushort of such a
            // program read the pool, the SADDR part was left out and an index outside the pool was clamped silently.
            const bool pool_candidate = ctx.has_code_pool && (m == "global_load_dword" || m == "global_load_ushort") &&
                                        ins.mem_vdata < ctx.max_v &&
                                        ((ins.flat_saddr < 0x7Du) ? (ins.flat_saddr + 1u < ctx.max_s && ins.mem_vaddr < ctx.max_v)
                                                                 : (ins.mem_vaddr + 1u < ctx.max_v));
            if (pool_candidate) {
                std::string pva;
                if (ins.flat_saddr < 0x7Du) {
                    pva = "uint64_t(int64_t((uint64_t(" + SgprName(ins.flat_saddr + 1u, ctx.max_s) + ") << 32) | uint64_t(" +
                          SgprName(ins.flat_saddr, ctx.max_s) + ")) + int64_t(uint64_t(" + va + ")) + int64_t(" +
                          std::to_string(ins.flat_offset) + "))";
                } else {
                    pva = "uint64_t(int64_t((uint64_t(" + VgprName(ins.mem_vaddr + 1u, ctx.max_v) + ") << 32) | uint64_t(" + va +
                          ")) + int64_t(" + std::to_string(ins.flat_offset) + "))";
                }
                os << "{ uint64_t _pva = " << pva << "; if (uint(_pva >> 32) == 0x50430000u) { if ("
                   << EmitLaneActiveExpr(ctx) << ") { uint _ba = uint(_pva); uint _pi = (_ba >> 2) - " << ctx.code_pool_base_dw
                   << "u; uint _dw = 0u; if (_pi < " << ctx.code_pool_count << "u) _dw = kCodePool[_pi]; else Rdna2_NetReport("
                   << ins.pc_dword << "u, " << static_cast<std::uint32_t>(NetSiteKind::CodePoolOutOfRange) << "u, _ba >> 2); ";
                if (m == "global_load_ushort") {
                    os << vd << " = (_dw >> ((_ba & 2u) * 8u)) & 0xFFFFu; } } else {\n";
                } else {
                    os << vd << " = _dw; } } else {\n";
                }
            }
            {
                const bool has_saddr = (ins.flat_saddr < 0x7Du);
                const bool saddr_ok = !has_saddr || (ins.flat_saddr + 1u < ctx.max_s);
                const bool vaddr_ok = has_saddr ? (ins.mem_vaddr < ctx.max_v) : (ins.mem_vaddr + 1u < ctx.max_v);
                const std::uint32_t eff_cnt = (std::max<std::uint32_t>)(1u, cnt);
                const bool load_ok = is_load && (ins.mem_vdata + eff_cnt <= ctx.max_v);
                const bool store_ok = is_store && (ins.ds_data0 + eff_cnt <= ctx.max_v);
                std::string atomic_op;
                if (is_atomic && m.size() > 14u) atomic_op = m.substr(14u);
                const bool atomic_ok =
                    is_atomic && !atomic_op.empty() &&
                    (ins.ds_data0 + ((atomic_op == "cmpswap") ? 2u : 1u) <= ctx.max_v) &&
                    (!ins.mem_glc || ins.mem_vdata < ctx.max_v);
                const bool known_load =
                    (m == "global_load_ubyte" || m == "global_load_sbyte" || m == "global_load_ushort" ||
                     m == "global_load_sshort" || m == "global_load_dword" || m == "global_load_dwordx2" ||
                     m == "global_load_dwordx3" || m == "global_load_dwordx4");
                const bool known_store =
                    (m == "global_store_dword" || m == "global_store_dwordx2" ||
                     m == "global_store_dwordx3" || m == "global_store_dwordx4");
                const bool known_atomic =
                    (atomic_op == "add" || atomic_op == "sub" || atomic_op == "umin" || atomic_op == "umax" ||
                     atomic_op == "smin" || atomic_op == "smax" || atomic_op == "and" || atomic_op == "or" ||
                     atomic_op == "xor" || atomic_op == "swap" || atomic_op == "cmpswap" ||
                     atomic_op == "fmin" || atomic_op == "fmax");

                if (saddr_ok && vaddr_ok && ((load_ok && known_load) || (store_ok && known_store) || (atomic_ok && known_atomic))) {
                    std::string gva_expr;
                    if (has_saddr) {
                        const std::string slo = SgprName(ins.flat_saddr, ctx.max_s);
                        const std::string shi = SgprName(ins.flat_saddr + 1u, ctx.max_s);
                        gva_expr = "uint64_t(int64_t((uint64_t(" + shi + ") << 32) | uint64_t(" + slo +
                                   ")) + int64_t(uint64_t(" + va + ")) + int64_t(" + std::to_string(ins.flat_offset) + "))";
                    } else {
                        const std::string vhi = VgprName(ins.mem_vaddr + 1u, ctx.max_v);
                        gva_expr = "uint64_t(int64_t((uint64_t(" + vhi + ") << 32) | uint64_t(" + va +
                                   ")) + int64_t(" + std::to_string(ins.flat_offset) + "))";
                    }

                    if (ctx.has_fssm_va_dir) {
                        handled = EmitVaDirAccess(os, ctx, ins, gva_expr, load_ok, store_ok, atomic_ok,
                                                  atomic_op, eff_cnt, ins.ds_data0);
                    } else if (!ctx.container->root_abi.has_fssm_abi && (ctx.has_srv_t0 || ctx.has_uav_u0)) {
                        const std::string& rbuf = (is_load && ctx.has_srv_t0) ? std::string("g_srv0") : std::string("g_uav0");
                        const bool has_w = ctx.has_uav_u0;
                        if (load_ok) {
                            os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ba = uint(" << gva_expr << "); ";
                            if (m == "global_load_ubyte") {
                                os << vd << " = (" << rbuf << ".Load(_ba & ~3u) >> ((_ba & 3u) * 8u)) & 0xFFu;";
                            } else if (m == "global_load_sbyte") {
                                os << vd << " = asuint((asint(" << rbuf << ".Load(_ba & ~3u)) << ((3u - (_ba & 3u)) * 8u)) >> 24);";
                            } else if (m == "global_load_ushort") {
                                os << vd << " = (" << rbuf << ".Load(_ba & ~3u) >> ((_ba & 2u) * 8u)) & 0xFFFFu;";
                            } else if (m == "global_load_sshort") {
                                os << vd << " = asuint((asint(" << rbuf << ".Load(_ba & ~3u)) << ((2u - (_ba & 2u)) * 8u)) >> 16);";
                            } else if (eff_cnt == 1u) {
                                os << vd << " = " << rbuf << ".Load(_ba);";
                            } else {
                                os << "uint" << eff_cnt << " _ldv = " << rbuf << ".Load" << eff_cnt << "(_ba); ";
                                static const char* const kXyzw[4] = {"x", "y", "z", "w"};
                                for (std::uint32_t k = 0u; k < eff_cnt; ++k) {
                                    os << VgprName(ins.mem_vdata + k, ctx.max_v) << " = _ldv." << kXyzw[k] << "; ";
                                }
                            }
                            os << " }\n";
                            handled = true;
                        } else if (store_ok && has_w) {
                            const std::uint32_t sd0 = ins.ds_data0;
                            os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ba = uint(" << gva_expr << "); g_uav0.Store"
                               << (eff_cnt > 1u ? std::to_string(eff_cnt) : "") << "(_ba, "
                               << (eff_cnt > 1u ? ("uint" + std::to_string(eff_cnt) + "(") : "");
                            for (std::uint32_t k = 0u; k < eff_cnt; ++k) {
                                if (k > 0u) os << ", ";
                                os << VgprName(sd0 + k, ctx.max_v);
                            }
                            if (eff_cnt > 1u) os << ")";
                            os << "); }\n";
                            handled = true;
                        } else if (atomic_ok && has_w) {
                            if (atomic_op == "fmin" || atomic_op == "fmax") {
                                const char* fn = (atomic_op == "fmin") ? "min" : "max";
                                os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _ba = uint(" << gva_expr
                                   << "); uint _cur = g_uav0.Load(_ba); uint _orig = _cur; "
                                   << NetCasLoopHead(ins.pc_dword, NetSiteKind::RawUavFloatMinMaxCas, true)
                                   << "uint _want = asuint(" << fn << "(asfloat(_cur), asfloat(" << VgprName(ins.ds_data0, ctx.max_v)
                                   << "))); uint _prev = 0u; g_uav0.InterlockedCompareExchange(_ba, _cur, _want, _prev); "
                                   << "_orig = _prev; if (_prev == _cur) break; _cur = _prev; }";
                                if (ins.mem_glc) os << " " << vd << " = _orig;";
                                os << " }\n";
                                handled = true;
                            } else {
                                handled = EmitRawIntegerAtomic(os, ctx, ins, {}, "g_uav0", "uint(" + gva_expr + ")", ins.ds_data0, vd);
                            }
                        }
                    }
                }
            }
            if (pool_candidate) os << "} }\n";
            break;
        }

        case InstEncoding::Mimg: {
            if (ins.opcode == 0xE6u || ins.opcode == 0xE7u) {
                const bool wide = (ins.opcode == 0xE7u);
                const std::uint32_t vd = ins.mem_vdata;
                if (!ins.mimg_a16 && !ins.mimg_d16 && vd + 3u < ctx.max_v && ins.mem_srsrc + 1u < ctx.max_s &&
                    (ctx.has_fssm_va_dir || (!ctx.container->root_abi.has_fssm_abi && ctx.has_srv_t0))) {
                    const std::string ptr_lo = MimgAddrReg(ctx, ins, 0u);
                    const std::string ptr_hi = wide ? MimgAddrReg(ctx, ins, 1u) : "0u";
                    const std::uint32_t base_i = wide ? 2u : 1u;
                    const std::string tmax_e = "asfloat(" + MimgAddrReg(ctx, ins, base_i) + ")";
                    const std::string orig_e = "float3(asfloat(" + MimgAddrReg(ctx, ins, base_i + 1u) + "), asfloat(" +
                                               MimgAddrReg(ctx, ins, base_i + 2u) + "), asfloat(" + MimgAddrReg(ctx, ins, base_i + 3u) + "))";
                    const std::string dir_e = "float3(asfloat(" + MimgAddrReg(ctx, ins, base_i + 4u) + "), asfloat(" +
                                              MimgAddrReg(ctx, ins, base_i + 5u) + "), asfloat(" + MimgAddrReg(ctx, ins, base_i + 6u) + "))";
                    const std::string inv_e = "float3(asfloat(" + MimgAddrReg(ctx, ins, base_i + 7u) + "), asfloat(" +
                                              MimgAddrReg(ctx, ins, base_i + 8u) + "), asfloat(" + MimgAddrReg(ctx, ins, base_i + 9u) + "))";
                    const std::string sr0 = SgprName(ins.mem_srsrc, ctx.max_s);
                    const std::string sr1 = SgprName(ins.mem_srsrc + 1u, ctx.max_s);

                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { "
                       << "uint _plo = " << ptr_lo << "; uint _phi = " << ptr_hi << "; "
                       << "uint64_t _bbase = ((uint64_t(" << sr1 << " & 0xFFu) << 32) | uint64_t(" << sr0 << ")) << 8; "
                       << "uint64_t _p64 = (uint64_t(_phi) << 32) | uint64_t(_plo); "
                       << "uint64_t _nva = _bbase + ((_p64 >> 3) << 6); "
                       << "uint _bkind = _plo & 7u; bool _bsort = ((" << sr1 << " & 0x80000000u) != 0u); "
                       << "float _btmax = " << tmax_e << "; float3 _borig = " << orig_e << "; float3 _bdir = " << dir_e
                       << "; float3 _binv = " << inv_e << "; uint4 _bres = uint4(0x7F800000u, 0x3F800000u, 0u, 0u); ";
                    if (ctx.has_fssm_va_dir) {
                        os << "uint4 _pe = Rdna2_VaDirResolve(_nva, " << ins.pc_dword << "u); "
                           << "uint _bo = _pe.z; uint _ok0 = (_pe.w & 1u); ";
                    } else {
                        os << "uint _bo = uint(_nva); uint _ok0 = 1u; ";
                    }
                    os << "if ((_bkind & 6u) == 4u) { "
                       << "uint4 _ch = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu); "
                       << "uint4 _w0 = 0u, _w1 = 0u, _w2 = 0u, _w3 = 0u, _w4 = 0u, _w5 = 0u; uint _ok1 = 0u; "
                       << "if (_ok0 != 0u) { ";
                    const char* bvh_buf = ctx.has_fssm_va_dir ? "_nb0" : "g_srv0";
                    if (ctx.has_fssm_va_dir) {
                        os << "ByteAddressBuffer _nb0 = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.x)]; ";
                    }
                    os << "_ch = " << bvh_buf << ".Load4(_bo); _w0 = " << bvh_buf << ".Load4(_bo + 16u); _w1 = "
                       << bvh_buf << ".Load4(_bo + 32u); _w2 = " << bvh_buf << ".Load4(_bo + 48u); } ";
                    os << "if (_bkind == 5u) { ";
                    if (ctx.has_fssm_va_dir) {
                        os << "uint64_t _nva2 = _nva + 64ULL; "
                           << "uint4 _pe2 = Rdna2_VaDirResolve(_nva2, " << ins.pc_dword << "u); "
                           << "_ok1 = (_pe2.w & 1u); "
                           << "if (_ok1 != 0u) { ByteAddressBuffer _nb1 = ResourceDescriptorHeap[NonUniformResourceIndex(_pe2.x)]; "
                           << "uint _bo2 = _pe2.z; _w3 = _nb1.Load4(_bo2); _w4 = _nb1.Load4(_bo2 + 16u); _w5 = _nb1.Load4(_bo2 + 32u); } ";
                    } else {
                        os << "_ok1 = 1u; _w3 = g_srv0.Load4(_bo + 64u); _w4 = g_srv0.Load4(_bo + 80u); _w5 = g_srv0.Load4(_bo + 96u); ";
                    }
                    os << "} float _bf[24]; if (_bkind == 5u) { "
                       << "_bf[0]=asfloat(_w0.x); _bf[1]=asfloat(_w0.y); _bf[2]=asfloat(_w0.z); _bf[3]=asfloat(_w0.w); "
                       << "_bf[4]=asfloat(_w1.x); _bf[5]=asfloat(_w1.y); _bf[6]=asfloat(_w1.z); _bf[7]=asfloat(_w1.w); "
                       << "_bf[8]=asfloat(_w2.x); _bf[9]=asfloat(_w2.y); _bf[10]=asfloat(_w2.z); _bf[11]=asfloat(_w2.w); "
                       << "_bf[12]=asfloat(_w3.x); _bf[13]=asfloat(_w3.y); _bf[14]=asfloat(_w3.z); _bf[15]=asfloat(_w3.w); "
                       << "_bf[16]=asfloat(_w4.x); _bf[17]=asfloat(_w4.y); _bf[18]=asfloat(_w4.z); _bf[19]=asfloat(_w4.w); "
                       << "_bf[20]=asfloat(_w5.x); _bf[21]=asfloat(_w5.y); _bf[22]=asfloat(_w5.z); _bf[23]=asfloat(_w5.w); "
                       << "} else { uint _hw[12] = { _w0.x, _w0.y, _w0.z, _w0.w, _w1.x, _w1.y, _w1.z, _w1.w, _w2.x, _w2.y, _w2.z, _w2.w }; "
                       << "[unroll] for (uint _hk = 0u; _hk < 12u; ++_hk) { "
                       << "_bf[_hk*2u] = f16tof32(_hw[_hk] & 0xFFFFu); _bf[_hk*2u+1u] = f16tof32((_hw[_hk] >> 16) & 0xFFFFu); } _ok1 = _ok0; } "
                       << "float3 _invc = min(max(_binv, asfloat(0xFF7FFFFFu)), asfloat(0x7F7FFFFFu)); "
                       << "uint4 _vmask = uint4(_ok0, _ok0, _ok0 & _ok1, _ok0 & _ok1); "
                       << "uint4 _oids = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu); "
                       << "float4 _odist = float4(asfloat(0x7F800000u), asfloat(0x7F800000u), asfloat(0x7F800000u), asfloat(0x7F800000u)); "
                       << "bool _bh0, _bh1, _bh2, _bh3; "
                       << "float _bd0 = Rdna2_BvhSlab(float3(_bf[0], _bf[1], _bf[2]), float3(_bf[3], _bf[4], _bf[5]), _btmax, _borig, _invc, _bh0); "
                       << "float _bd1 = Rdna2_BvhSlab(float3(_bf[6], _bf[7], _bf[8]), float3(_bf[9], _bf[10], _bf[11]), _btmax, _borig, _invc, _bh1); "
                       << "float _bd2 = Rdna2_BvhSlab(float3(_bf[12], _bf[13], _bf[14]), float3(_bf[15], _bf[16], _bf[17]), _btmax, _borig, _invc, _bh2); "
                       << "float _bd3 = Rdna2_BvhSlab(float3(_bf[18], _bf[19], _bf[20]), float3(_bf[21], _bf[22], _bf[23]), _btmax, _borig, _invc, _bh3); "
                       << "if (_bh0 && _vmask.x != 0u && _ch.x != 0xFFFFFFFFu) { _oids.x = _ch.x; _odist.x = _bd0; } "
                       << "if (_bh1 && _vmask.y != 0u && _ch.y != 0xFFFFFFFFu) { _oids.y = _ch.y; _odist.y = _bd1; } "
                       << "if (_bh2 && _vmask.z != 0u && _ch.z != 0xFFFFFFFFu) { _oids.z = _ch.z; _odist.z = _bd2; } "
                       << "if (_bh3 && _vmask.w != 0u && _ch.w != 0xFFFFFFFFu) { _oids.w = _ch.w; _odist.w = _bd3; } "
                       << "_bres = Rdna2_BvhSort4(_oids, _odist, _bsort); "
                       << "} else if (_bkind < 4u && _ok0 != 0u) { ";
                    const char* tri_buf = ctx.has_fssm_va_dir ? "_nb0" : "g_srv0";
                    if (ctx.has_fssm_va_dir) {
                        os << "ByteAddressBuffer _nb0 = ResourceDescriptorHeap[NonUniformResourceIndex(_pe.x)]; ";
                    }
                    os << "uint _idw = " << tri_buf << ".Load(_bo + 60u) >> (_bkind * 8u); "
                       << "uint _vi = _idw & 3u; uint _vj = (_idw >> 2) & 3u; uint _vf = (3u - _vi - _vj) & 3u; "
                       << "uint _vmap = (_bkind == 0u) ? 0x210u : ((_bkind == 1u) ? 0x231u : ((_bkind == 2u) ? 0x432u : 0x042u)); "
                       << "uint3 _tv0 = " << tri_buf << ".Load3(_bo + (((_vmap >> (_vf * 4u)) & 0xFu) * 12u)); "
                       << "uint3 _tv1 = " << tri_buf << ".Load3(_bo + (((_vmap >> (_vi * 4u)) & 0xFu) * 12u)); "
                       << "uint3 _tv2 = " << tri_buf << ".Load3(_bo + (((_vmap >> (_vj * 4u)) & 0xFu) * 12u)); "
                       << "_bres = Rdna2_BvhTriTest(_tv0, _tv1, _tv2, _borig, _bdir, _binv); } ";
                    os << VgprName(vd, ctx.max_v) << " = _bres.x; " << VgprName(vd + 1u, ctx.max_v) << " = _bres.y; "
                       << VgprName(vd + 2u, ctx.max_v) << " = _bres.z; " << VgprName(vd + 3u, ctx.max_v) << " = _bres.w; }\n";
                    handled = true;
                }
                break;
            }
            std::string use_tex;
            std::uint32_t use_kind = ctx.default_tex_kind;
            const bool atomic = UnsignedImageAtomic(m) != nullptr;
            const bool is_store_op = (m == "image_store" || m == "image_store_mip");
            const bool is_uav_only_op = (is_store_op || atomic);
            const bool is_load_or_resinfo = (m == "image_load" || m == "image_load_mip" || m == "image_msaa_load" || m == "image_get_resinfo");
            bool bound_is_uav = is_uav_only_op;
            if (ins.mem_srsrc < 128u && pre_prov.loaded_rsrc_idx[ins.mem_srsrc] >= 0) {
                const auto& rinfo = (*ctx.decl_resources)[static_cast<std::size_t>(pre_prov.loaded_rsrc_idx[ins.mem_srsrc])];
                if ((is_uav_only_op || is_load_or_resinfo) && rinfo.res_type == PsvResourceType::UavTyped && rinfo.res_kind != 10u) {
                    use_tex = rinfo.hlsl_name;
                    use_kind = rinfo.res_kind;
                    bound_is_uav = true;
                } else if (!is_uav_only_op && rinfo.res_type == PsvResourceType::SrvTyped && rinfo.res_kind != 10u) {
                    use_tex = rinfo.hlsl_name;
                    use_kind = rinfo.res_kind;
                    bound_is_uav = false;
                }
            }
            if (use_tex.empty() && !is_uav_only_op && !ctx.container->root_abi.has_fssm_abi) {
                use_tex = ctx.default_tex_name;
            }

            const bool is_cmp_op = IsMimgCmpMnemonic(m);
            const bool needs_std_samp =
                (m.find("sample") != std::string::npos || m.find("gather") != std::string::npos || m == "image_get_lod") &&
                !is_cmp_op;
            const bool needs_cmp_samp = is_cmp_op;
            const bool has_dyn_samp = (ins.mimg_ssamp < ctx.max_s && ins.mimg_ssamp < 128u &&
                                       pre_prov.loaded_desc_kind[ins.mimg_ssamp] == HeapPtrKind::SampHeap16B);
            std::string samp_idx_expr = "2043u";
            std::string cmp_samp_idx_expr = "2046u";
            if (has_dyn_samp) {
                samp_idx_expr = "NonUniformResourceIndex(Rdna2_SamplerSlot(" + SgprName(ins.mimg_ssamp, ctx.max_s) + ", " +
                                std::to_string(ins.pc_dword) + "u, 2043u))";
                cmp_samp_idx_expr = "NonUniformResourceIndex(Rdna2_SamplerSlot(" + SgprName(ins.mimg_ssamp, ctx.max_s) +
                                    ", " + std::to_string(ins.pc_dword) + "u, 2046u))";
            } else if (ins.mimg_ssamp + 2u < ctx.max_s) {
                // Inline gfx10 S# StaticSampler in s[ssamp..ssamp+2]: dekodiere Filter + Clamp + CompareFunc
                // auf die reservierten Presets SamplerDescriptorHeap[2040..2047].
                const std::string sw0 = SgprName(ins.mimg_ssamp, ctx.max_s);
                const std::string sw2 = SgprName(ins.mimg_ssamp + 2u, ctx.max_s);
                samp_idx_expr = "(2040u + ((((" + sw2 + " >> 20) & 3u) >= 2u || ((" + sw2 + " >> 22) & 3u) >= 2u) ? 4u : "
                                "((((" + sw2 + " >> 20) & 3u) != 0u || ((" + sw2 + " >> 22) & 3u) != 0u) ? 2u : 0u)) + "
                                "((((" + sw0 + ") & 7u) >= 2u) ? 1u : 0u))";
                cmp_samp_idx_expr = "(((((" + sw0 + ") >> 12) & 7u) >= 4u) ? 2047u : 2046u)";
            }

            if (!use_tex.empty() && !atomic) {
                const bool synth_std = needs_std_samp && (has_dyn_samp || ctx.samp_name.empty()) && ctx.max_sm_minor >= 6u;
                const bool synth_cmp = needs_cmp_samp && (has_dyn_samp || ctx.cmp_samp_name.empty()) && ctx.max_sm_minor >= 6u;
                const std::string eff_smp = synth_std ? "_bsmp" : ctx.samp_name;
                const std::string eff_csmp = synth_cmp ? "_bcsmp" : ctx.cmp_samp_name;
                std::ostringstream bound_os;
                if (EmitMimgAccess(bound_os, ctx, ins, use_tex, use_kind, eff_smp, eff_csmp, inside_varying, dt, bound_is_uav)) {
                    if (synth_std || synth_cmp) {
                        os << "{ ";
                        if (synth_std) os << "SamplerState _bsmp = SamplerDescriptorHeap[" << samp_idx_expr << "]; ";
                        if (synth_cmp) os << "SamplerComparisonState _bcsmp = SamplerDescriptorHeap[" << cmp_samp_idx_expr << "]; ";
                        os << bound_os.str() << "}\n";
                    } else {
                        os << bound_os.str();
                    }
                    handled = true;
                }
            }
            if (!handled && ctx.max_sm_minor >= 6u && ins.mem_srsrc < ctx.max_s && (!atomic || use_tex.empty())) {
                std::ostringstream sub_os;
                std::uint32_t b_kind = 2u;
                if (ins.mimg_dim == 0u) b_kind = 1u;
                else if (ins.mimg_dim == 2u) b_kind = 4u;
                else if (ins.mimg_dim == 3u) b_kind = 5u;
                else if (ins.mimg_dim == 4u) b_kind = 6u;
                else if (ins.mimg_dim == 5u) b_kind = 7u;
                else if (ins.mimg_dim == 6u) b_kind = 3u;
                else if (ins.mimg_dim == 7u) b_kind = 8u;
                if (ins.mem_srsrc < 128u && pre_prov.loaded_res_kind[ins.mem_srsrc] >= 1u &&
                    pre_prov.loaded_res_kind[ins.mem_srsrc] <= 9u) {
                    b_kind = pre_prov.loaded_res_kind[ins.mem_srsrc];
                }

                const bool synth_std = needs_std_samp && (has_dyn_samp || ctx.samp_name.empty());
                const bool synth_cmp = needs_cmp_samp && (has_dyn_samp || ctx.cmp_samp_name.empty());
                const std::string bsmp = synth_std ? "_bsmp" : ctx.samp_name;
                const std::string bcsmp = synth_cmp ? "_bcsmp" : ctx.cmp_samp_name;
                const bool heap_uav_tex = is_uav_only_op || (is_load_or_resinfo && pre_prov.IsImageUav(ins.mem_srsrc));
                if (EmitMimgAccess(sub_os, ctx, ins, "_btex", b_kind, bsmp, bcsmp, inside_varying, dt, heap_uav_tex)) {
                    std::string bty = "Texture2D<float4>";
                    // DMASK counts data dwords (ISA 8.2): 0x3 is a 64-bit atomic, except for cmpswap,
                    // where it carries source and compare value of a 32-bit atomic (0xF: 64-bit cmpswap).
                    const bool atomic64 = (m == "image_atomic_cmpswap") ? ins.mimg_raw_dmask == 0xFu : ins.mimg_raw_dmask == 3u;
                    if (atomic) bty = std::string(AtomicImageType(b_kind)) + (atomic64 ? "<uint64_t>" : "<uint>");
                    else if (heap_uav_tex) {
                        if (b_kind == 1u) bty = "RWTexture1D<float4>";
                        else if (b_kind == 4u) bty = "RWTexture3D<float4>";
                        else if (b_kind == 6u) bty = "RWTexture1DArray<float4>";
                        else if (b_kind == 7u || b_kind == 5u || b_kind == 9u) bty = "RWTexture2DArray<float4>";
                        else bty = "RWTexture2D<float4>";
                    } else {
                        if (b_kind == 1u) bty = "Texture1D<float4>";
                        else if (b_kind == 3u) bty = "Texture2DMS<float4>";
                        else if (b_kind == 4u) bty = "Texture3D<float4>";
                        else if (b_kind == 5u) bty = "TextureCube<float4>";
                        else if (b_kind == 6u) bty = "Texture1DArray<float4>";
                        else if (b_kind == 7u) bty = "Texture2DArray<float4>";
                        else if (b_kind == 8u) bty = "Texture2DMSArray<float4>";
                        else if (b_kind == 9u) bty = "TextureCubeArray<float4>";
                    }
                    os << "{ " << bty << " _btex = ResourceDescriptorHeap[NonUniformResourceIndex(Rdna2_HeapSlot("
                       << SgprName(ins.mem_srsrc, ctx.max_s) << ", " << ins.pc_dword << "u))]; ";
                    if (synth_std) {
                        os << "SamplerState _bsmp = SamplerDescriptorHeap[" << samp_idx_expr << "]; ";
                    }
                    if (synth_cmp) {
                        os << "SamplerComparisonState _bcsmp = SamplerDescriptorHeap[" << cmp_samp_idx_expr << "]; ";
                    }
                    os << sub_os.str() << "}\n";
                    handled = true;
                }
            }
            break;
        }

        case InstEncoding::Mubuf:
        case InstEncoding::Mtbuf: {
            // PKT-33 (RA P0-02): BUFFER_GL0_INV/GL1_INV invalidate the per-CU / shader-array caches so later loads see
            // other waves' writes; they have no operands. Before, they ran as a load into v0 (destroying the thread id
            // of a compute shader). The host equivalent is a device-scope memory barrier without a group sync.
            if (ins.mnemonic == "buffer_gl0_inv" || ins.mnemonic == "buffer_gl1_inv") {
                os << "DeviceMemoryBarrier();\n";
                handled = true;
                break;
            }
            if (ins.mem_vdata >= ctx.max_v) {
                dt.Drop(ins, "MUBUF/MTBUF vdata out of range");
                break;
            }
            const std::uint32_t vd = ins.mem_vdata;
            const std::uint32_t va = (ins.mem_vaddr < ctx.max_v) ? ins.mem_vaddr : 0u;
            const std::string soff = (ins.mem_soffset < 106u && ins.mem_soffset < ctx.max_s)
                                         ? (" + " + SgprName(ins.mem_soffset, ctx.max_s))
                                         : ((ins.mem_soffset > 128u && ins.mem_soffset <= 192u)
                                                ? (" + " + std::to_string(ins.mem_soffset - 128u) + "u")
                                                : std::string());
            const DeclResourceInfo* bound_res = nullptr;
            if (ins.mem_srsrc < 128u && pre_prov.loaded_rsrc_idx[ins.mem_srsrc] >= 0) {
                bound_res = &(*ctx.decl_resources)[static_cast<std::size_t>(pre_prov.loaded_rsrc_idx[ins.mem_srsrc])];
            }
            const std::uint8_t prov_kind = (ins.mem_srsrc < 128u) ? pre_prov.loaded_res_kind[ins.mem_srsrc] : 0u;
            const std::uint16_t prov_stride = (ins.mem_srsrc < 128u) ? pre_prov.loaded_byte_stride[ins.mem_srsrc] : 0u;
            // An indexed constant buffer uses float4 register numbers. Scalar SMEM
            // offsets and MUBUF OFFEN are byte offsets and do not use this stride.
            const bool constant_buffer = bound_res ? bound_res->res_kind == 13u : prov_kind == 13u;
            const std::uint32_t idx_stride = constant_buffer ? 16u :
                (bound_res && bound_res->byte_stride >= 4u && bound_res->res_kind != 10u)
                    ? bound_res->byte_stride
                    : ((prov_stride >= 4u && prov_kind != 10u) ? static_cast<std::uint32_t>(prov_stride) : 4u);
            const std::string stride_str = std::to_string(idx_stride) + "u";

            std::string byte_addr = std::to_string(ins.mem_offset) + "u" + soff;
            std::string elem_idx = "(" + std::to_string(ins.mem_offset >> 2) + "u)";
            if (ins.mem_idxen && ins.mem_offen) {
                byte_addr = "((" + VgprName(va, ctx.max_v) + " * " + stride_str + ") + " + VgprName(va + 1u, ctx.max_v) + " + " + byte_addr + ")";
                elem_idx = "(" + VgprName(va, ctx.max_v) + " + ((" + VgprName(va + 1u, ctx.max_v) + " + " + std::to_string(ins.mem_offset) + "u) >> 2))";
            } else if (ins.mem_idxen) {
                byte_addr = "((" + VgprName(va, ctx.max_v) + " * " + stride_str + ") + " + byte_addr + ")";
                elem_idx = "(" + VgprName(va, ctx.max_v) + " + " + std::to_string(ins.mem_offset >> 2) + "u)";
            } else if (ins.mem_offen) {
                byte_addr = "(" + VgprName(va, ctx.max_v) + " + " + byte_addr + ")";
                elem_idx = "((" + byte_addr + ") >> 2)";
            }

            const bool is_atomic = m.find("atomic") != std::string::npos;
            const bool is_store = m.find("store") != std::string::npos;
            const std::uint32_t cnt = ins.mem_vdata_width;

            // Inline V# in spilled user-data compute shaders -> 64-bit guest VA directory (_xsx_va_dir)
            if (!bound_res && prov_kind == 0u && ctx.has_spilled_user_data && ctx.has_fssm_va_dir &&
                ins.mem_srsrc + 1u < ctx.max_s) {
                const bool is_load = !is_store && !is_atomic;
                const std::uint32_t eff_cnt = (ins.encoding == InstEncoding::Mtbuf)
                                                  ? 1u
                                                  : (std::max<std::uint32_t>)(1u, cnt);
                const auto ap = m.find("_atomic_");
                const std::string atomic_op = (ap != std::string::npos) ? std::string(m.substr(ap + 8u)) : std::string();
                const std::uint32_t need_v = (atomic_op == "cmpswap") ? 2u : (std::max<std::uint32_t>)(1u, cnt);
                if (vd + need_v <= ctx.max_v) {
                    const std::string rlo = SgprName(ins.mem_srsrc, ctx.max_s);
                    const std::string rhi = SgprName(ins.mem_srsrc + 1u, ctx.max_s);
                    const std::string idx_off = ins.mem_idxen
                        ? ("int64_t(uint64_t(" + VgprName(va, ctx.max_v) + ") * uint64_t((" + rhi + " >> 16) & 0x3FFFu))")
                        : std::string("0LL");
                    std::string off_part = "0LL";
                    if (ins.mem_offen) {
                        const std::string voff = VgprName(va + (ins.mem_idxen ? 1u : 0u), ctx.max_v);
                        off_part = ins.mem_idxen ? ("int64_t(uint64_t(" + voff + "))")
                                                 : ("int64_t(asint(" + voff + "))");
                    }
                    const std::string soff_signed = (ins.mem_soffset < 106u && ins.mem_soffset < ctx.max_s)
                        ? (" + int64_t(asint(" + SgprName(ins.mem_soffset, ctx.max_s) + "))")
                        : ((ins.mem_soffset > 128u && ins.mem_soffset <= 192u)
                               ? (" + " + std::to_string(ins.mem_soffset - 128u) + "LL")
                               : std::string());
                    const std::string gva_expr = "uint64_t(int64_t(((uint64_t(" + rhi + " & 0xFFFFu) << 32) | uint64_t(" +
                                                 rlo + "))) + " + idx_off + " + " + off_part + " + " +
                                                 std::to_string(ins.mem_offset) + "LL" + soff_signed + ")";
                    if (EmitVaDirAccess(os, ctx, ins, gva_expr, is_load, is_store, is_atomic, atomic_op, eff_cnt, vd)) {
                        handled = true;
                        break;
                    }
                }
            }

            // Typed Buffer<float4> / RWBuffer<float4> Pfad (res_kind == 10, gebunden oder SM 6.6 Heap-Indexed)
            if (!bound_res && prov_kind == 10u && ctx.container->root_abi.has_fssm_abi &&
                ctx.max_sm_minor >= 6u && ins.mem_srsrc < ctx.max_s) {
                const auto slot = SgprName(ins.mem_srsrc, ctx.max_s);
                if (is_atomic) {
                    handled = EmitHeapBufferAtomic(os, ctx, ins, slot, byte_addr);
                } else {
                    // IDXEN counts formatted elements. SOFFSET, OFFEN and the
                    // instruction offset are bytes within that sequence.
                    std::string offset = std::to_string(ins.mem_offset) + "u" + soff;
                    if (ins.mem_offen)
                        offset += " + " + VgprName(va + (ins.mem_idxen ? 1u : 0u), ctx.max_v);
                    const auto stride = prov_stride ? unsigned(prov_stride) : 4u;
                    std::string index = "((" + offset + ") / " + std::to_string(stride) + "u)";
                    if (ins.mem_idxen) index = "(" + VgprName(va, ctx.max_v) + " + " + index + ")";
                    const bool writable = is_store || pre_prov.loaded_rsrc_class[ins.mem_srsrc] == 0x303u;
                    EmitHeapTypedBuffer(os, ctx, ins, slot, index, writable, is_store);
                    handled = true;
                }
                break;
            }
            if (bound_res && bound_res->res_kind == 10u &&
                (bound_res->res_type == PsvResourceType::SrvTyped || bound_res->res_type == PsvResourceType::UavTyped)) {
                static const char* const kC[4] = {"x", "y", "z", "w"};
                if (is_store && bound_res->res_type == PsvResourceType::UavTyped) {
                    std::string sv[4] = {"0.0f", "0.0f", "0.0f", "0.0f"};
                    for (std::uint32_t k = 0u; k < cnt && k < 4u; ++k) sv[k] = "asfloat(" + VgprName(vd + k, ctx.max_v) + ")";
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << bound_res->hlsl_name << "[" << elem_idx
                       << "] = float4(" << sv[0] << ", " << sv[1] << ", " << sv[2] << ", " << sv[3] << "); }\n";
                    handled = true;
                    break;
                }
                if (!is_store && !is_atomic && bound_res->res_type == PsvResourceType::SrvTyped) {
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { float4 _tb = " << bound_res->hlsl_name << ".Load(int(" << elem_idx << "));";
                    for (std::uint32_t k = 0u; k < cnt && k < 4u; ++k) {
                        os << " " << VgprName(vd + k, ctx.max_v) << " = asuint(_tb." << kC[k] << ");";
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
            }

            std::string raw_uav;
            std::string raw_srv;
            if (bound_res) {
                if (bound_res->res_type == PsvResourceType::UavRaw || bound_res->res_type == PsvResourceType::UavStructured ||
                    bound_res->res_type == PsvResourceType::UavStructuredWithCounter) {
                    raw_uav = bound_res->hlsl_name;
                } else if (bound_res->res_type == PsvResourceType::SrvRaw || bound_res->res_type == PsvResourceType::SrvStructured) {
                    raw_srv = bound_res->hlsl_name;
                } else if (bound_res->res_type == PsvResourceType::Cbv && !bound_res->is_root_constant && !is_store && !is_atomic) {
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { uint _cbo = (" << byte_addr << ") >> 2;";
                    for (std::uint32_t k = 0u; k < cnt; ++k) {
                        os << " " << VgprName(vd + k, ctx.max_v) << " = " << bound_res->hlsl_name
                           << "[((_cbo + " << k << "u) >> 2) & 255u][(_cbo + " << k << "u) & 3u];";
                    }
                    os << " }\n";
                    handled = true;
                    break;
                }
            }
            if (raw_uav.empty() && !ctx.container->root_abi.has_fssm_abi && ctx.has_uav_u0) raw_uav = "g_uav0";
            if (raw_srv.empty() && !ctx.container->root_abi.has_fssm_abi && ctx.has_srv_t0) raw_srv = "g_srv0";
            if (raw_srv.empty()) raw_srv = raw_uav;

            std::string bindless_decl;
            const std::string heap_slot = ins.mem_srsrc < ctx.max_s
                ? "Rdna2_HeapSlot(" + SgprName(ins.mem_srsrc, ctx.max_s) + ", " + std::to_string(ins.pc_dword) + "u)"
                : std::string("0u");
            if ((is_store || is_atomic) && raw_uav.empty() && ctx.max_sm_minor >= 6u && ins.mem_srsrc < ctx.max_s) {
                bindless_decl = "RWByteAddressBuffer _buav = ResourceDescriptorHeap[NonUniformResourceIndex(" + heap_slot +
                                ")]; ";
                raw_uav = "_buav";
            } else if (!is_store && !is_atomic && raw_srv.empty() && ctx.max_sm_minor >= 6u && ins.mem_srsrc < ctx.max_s) {
                bindless_decl = pre_prov.IsRawUav(ins.mem_srsrc) ? "RWByteAddressBuffer " : "ByteAddressBuffer ";
                bindless_decl += "_bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(" + heap_slot + ")]; ";
                raw_srv = "_bsrv";
            }

            if (!bindless_decl.empty() && ctx.container->root_abi.has_fssm_abi) {
                byte_addr = "(" + byte_addr + " + _xsx_raw_offsets.Load(" + heap_slot + " * 4u))";
            }

            if (is_atomic && !raw_uav.empty()) {
                handled = EmitRawIntegerAtomic(os, ctx, ins, bindless_decl, raw_uav, byte_addr, vd, VgprName(vd, ctx.max_v));
            } else if (is_store && !raw_uav.empty() &&
                       (m.find("store_byte") != std::string::npos || m.find("store_short") != std::string::npos)) {
                // PKT-33 (RA P0-03): a byte or short store changes only its bytes. Each byte is merged into its
                // dword with an atomic AND/OR pair, so neighbouring bytes another lane or wave writes stay intact
                // (before, the whole dword was stored). _D16_HI variants store the high half of the register.
                const bool is_byte = m.find("store_byte") != std::string::npos;
                const bool d16_hi = m.find("_d16_hi") != std::string::npos;
                const std::string data = d16_hi ? "(" + VgprName(vd, ctx.max_v) + " >> 16)" : VgprName(vd, ctx.max_v);
                os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << bindless_decl << "uint _sa = " << byte_addr
                   << "; uint _sv = " << data << "; [unroll] for (uint _sb = 0u; _sb < " << (is_byte ? 1u : 2u)
                   << "u; ++_sb) { uint _ba = _sa + _sb; uint _sh = (_ba & 3u) * 8u; uint _so = 0u; " << raw_uav
                   << ".InterlockedAnd(_ba & ~3u, ~(0xFFu << _sh), _so); " << raw_uav
                   << ".InterlockedOr(_ba & ~3u, ((_sv >> (_sb * 8u)) & 0xFFu) << _sh, _so); } }\n";
                handled = true;
            } else if (is_store && !raw_uav.empty()) {
                os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << bindless_decl;
                if (cnt == 1u) os << raw_uav << ".Store(" << byte_addr << ", " << VgprName(vd, ctx.max_v) << ");";
                else if (cnt == 2u) os << raw_uav << ".Store2(" << byte_addr << ", uint2(" << VgprName(vd, ctx.max_v) << ", " << VgprName(vd + 1u, ctx.max_v) << "));";
                else if (cnt == 3u) os << raw_uav << ".Store3(" << byte_addr << ", uint3(" << VgprName(vd, ctx.max_v) << ", " << VgprName(vd + 1u, ctx.max_v) << ", " << VgprName(vd + 2u, ctx.max_v) << "));";
                else os << raw_uav << ".Store4(" << byte_addr << ", uint4(" << VgprName(vd, ctx.max_v) << ", " << VgprName(vd + 1u, ctx.max_v) << ", " << VgprName(vd + 2u, ctx.max_v) << ", " << VgprName(vd + 3u, ctx.max_v) << "));";
                os << " }\n";
                handled = true;
            } else if (!is_store && !is_atomic && !raw_srv.empty()) {
                if (ins.encoding == InstEncoding::Mtbuf) {
                    // tbuffer_load_format_* mit BUF_FMT_8_8_8_8_UNORM (32) bzw. BUF_FMT_2_10_10_10_UNORM (25)
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << bindless_decl << "uint _raw = " << raw_srv << ".Load(" << byte_addr << "); float4 _uf;";
                    if (ins.mtbuf_ufmt == 25u) {
                        os << " _uf = float4(float(_raw & 0x3FFu) / 1023.0f, float((_raw >> 10) & 0x3FFu) / 1023.0f, float((_raw >> 20) & 0x3FFu) / 1023.0f, float(_raw >> 30) / 3.0f);";
                    } else {
                        os << " _uf = float4(float(_raw & 0xFFu), float((_raw >> 8) & 0xFFu), float((_raw >> 16) & 0xFFu), float(_raw >> 24)) * (1.0f / 255.0f);";
                    }
                    static const char* const kC[4] = {"x", "y", "z", "w"};
                    for (std::uint32_t k = 0u; k < cnt && k < 4u; ++k) {
                        os << " " << VgprName(vd + k, ctx.max_v) << " = asuint(_uf." << kC[k] << ");";
                    }
                    os << " }\n";
                } else {
                    os << "if (" << EmitLaneActiveExpr(ctx) << ") { " << bindless_decl;
                    if (cnt == 1u) os << VgprName(vd, ctx.max_v) << " = " << raw_srv << ".Load(" << byte_addr << ");";
                    else if (cnt == 2u) os << "uint2 _ld = " << raw_srv << ".Load2(" << byte_addr << "); " << VgprName(vd, ctx.max_v) << " = _ld.x; " << VgprName(vd + 1u, ctx.max_v) << " = _ld.y;";
                    else if (cnt == 3u) os << "uint3 _ld = " << raw_srv << ".Load3(" << byte_addr << "); " << VgprName(vd, ctx.max_v) << " = _ld.x; " << VgprName(vd + 1u, ctx.max_v) << " = _ld.y; " << VgprName(vd + 2u, ctx.max_v) << " = _ld.z;";
                    else os << "uint4 _ld = " << raw_srv << ".Load4(" << byte_addr << "); " << VgprName(vd, ctx.max_v) << " = _ld.x; " << VgprName(vd + 1u, ctx.max_v) << " = _ld.y; " << VgprName(vd + 2u, ctx.max_v) << " = _ld.z; " << VgprName(vd + 3u, ctx.max_v) << " = _ld.w;";
                    os << " }\n";
                }
                handled = true;
            }
            break;
        }

        case InstEncoding::Exp: {
            // gfx10 EXP targets: 0..7 = mrt0..7, 8 = mrtz (SV_Depth), 9 = null, 12..15 = pos0..3, 32..63 = param0..31
            if (ins.exp_target == 9u || ins.exp_en == 0u) {
                if (ctx.stage == ShaderStage::Pixel && ins.exp_target == 9u && ins.exp_vm && !ctx.exec_is_const_all) {
                    os << "if (!(" << EmitLaneActiveExpr(ctx) << ")) { discard; }\n";
                }
                handled = true;
                break;
            }

            std::string ch_f[4] = {"0.0f", "0.0f", "0.0f", "1.0f"};
            std::string ch_u[4] = {"0u", "0u", "0u", "0x3F800000u"};
            if (ins.exp_compr) {
                if ((ins.exp_en & 0x3u) != 0u) {
                    const std::string r0 = VgprName(ins.exp_vsrc[0], ctx.max_v);
                    ch_f[0] = "f16tof32(" + r0 + " & 0xFFFFu)";
                    ch_f[1] = "f16tof32((" + r0 + " >> 16) & 0xFFFFu)";
                    ch_u[0] = "asuint(" + ch_f[0] + ")";
                    ch_u[1] = "asuint(" + ch_f[1] + ")";
                }
                if ((ins.exp_en & 0xCu) != 0u) {
                    const std::string r1 = VgprName(ins.exp_vsrc[1], ctx.max_v);
                    ch_f[2] = "f16tof32(" + r1 + " & 0xFFFFu)";
                    ch_f[3] = "f16tof32((" + r1 + " >> 16) & 0xFFFFu)";
                    ch_u[2] = "asuint(" + ch_f[2] + ")";
                    ch_u[3] = "asuint(" + ch_f[3] + ")";
                }
            } else {
                for (int c = 0; c < 4; ++c) {
                    if ((ins.exp_en & (1u << c)) != 0u) {
                        ch_u[c] = VgprName(ins.exp_vsrc[c], ctx.max_v);
                        ch_f[c] = "asfloat(" + ch_u[c] + ")";
                    }
                }
            }

            auto pack_for_elem = [&](const SignatureElement& el, bool clamp_mrt) -> std::string {
                if (el.packed_half_varying)
                    return "asfloat(uint4(" + ch_u[0] + ", " + ch_u[1] + ", " + ch_u[2] + ", " + ch_u[3] + "))";
                auto wrap_f = [&](const std::string& f) {
                    return clamp_mrt ? ("Rdna2_ClampColorExport(" + f + ")") : f;
                };
                std::vector<int> cs;
                for (int c = 0; c < 4; ++c) {
                    if ((el.mask & (1u << c)) != 0u) cs.push_back(c);
                }
                if (cs.empty()) cs.push_back(0);
                const std::string ty = HlslVectorType(el.component_type, el.mask);
                if (cs.size() == 1u) {
                    const int c = cs[0];
                    if (el.component_type == 1u) return ch_u[c];
                    if (el.component_type == 2u) return "asint(" + ch_u[c] + ")";
                    return wrap_f(ch_f[c]);
                }
                std::string expr = ty + "(";
                for (std::size_t k = 0; k < cs.size(); ++k) {
                    if (k > 0u) expr += ", ";
                    const int c = cs[k];
                    if (el.component_type == 1u) expr += ch_u[c];
                    else if (el.component_type == 2u) expr += "asint(" + ch_u[c] + ")";
                    else expr += wrap_f(ch_f[c]);
                }
                expr += ")";
                return expr;
            };

            const std::string vec4 = "float4(" + ch_f[0] + ", " + ch_f[1] + ", " + ch_f[2] + ", " + ch_f[3] + ")";
            const auto& outs = *ctx.outputs;

            if (ctx.stage == ShaderStage::Mesh && ins.exp_target == 20u) {
                os << "if (" << EmitLaneActiveExpr(ctx) << ") _xsx_primitive = " << ch_u[0] << ";\n";
                handled = true;
            } else if ((ctx.stage == ShaderStage::Vertex || ctx.stage == ShaderStage::Mesh) && ins.exp_target == 12u) {
                for (std::size_t idx = 0; idx < outs.size(); ++idx) {
                    if (UpperAscii(ResolveSemantic(outs[idx], false, ctx.stage)) == "SV_POSITION") {
                        os << "if (" << EmitLaneActiveExpr(ctx) << ") { output.out" << idx << " = " << vec4 << "; }\n";
                    }
                }
                handled = true;
            } else if ((ctx.stage == ShaderStage::Vertex || ctx.stage == ShaderStage::Mesh) &&
                       ins.exp_target >= 32u && ins.exp_target < 64u) {
                const std::uint32_t param_idx = ins.exp_target - 32u;
                if (param_idx < ctx.vs_param_regs.size()) {
                    const std::uint32_t target_reg = ctx.vs_param_regs[param_idx];
                    for (std::size_t idx = 0; idx < outs.size(); ++idx) {
                        const std::string sem = UpperAscii(ResolveSemantic(outs[idx], false, ctx.stage));
                        if (sem != "SV_POSITION" && outs[idx].register_index == target_reg) {
                            os << "if (" << EmitLaneActiveExpr(ctx) << ") { output.out" << idx << " = "
                               << pack_for_elem(outs[idx], false) << "; }\n";
                        }
                    }
                }
                handled = true;
            } else if (ctx.stage == ShaderStage::Pixel && ins.exp_target == 8u) {
                if (ins.exp_vm && !ctx.exec_is_const_all) {
                    os << "if (!(" << EmitLaneActiveExpr(ctx) << ")) { discard; }\n";
                }
                for (std::size_t idx = 0; idx < outs.size(); ++idx) {
                    if (IsDepthSemantic(UpperAscii(ResolveSemantic(outs[idx], false, ctx.stage)))) {
                        os << "if (" << EmitLaneActiveExpr(ctx) << ") { output.out" << idx << " = " << ch_f[0] << "; }\n";
                    }
                }
                handled = true;
            } else if (ctx.stage == ShaderStage::Pixel && ins.exp_target < 8u) {
                if (ins.exp_vm && !ctx.exec_is_const_all) {
                    os << "if (!(" << EmitLaneActiveExpr(ctx) << ")) { discard; }\n";
                }
                for (std::size_t idx = 0; idx < outs.size(); ++idx) {
                    const std::string sem = UpperAscii(ResolveSemantic(outs[idx], false, ctx.stage));
                    if (IsDepthSemantic(sem)) continue;
                    if (outs[idx].semantic_index == ins.exp_target || outs[idx].register_index == ins.exp_target) {
                        const bool clamp_mrt = (outs[idx].component_type == 3u || outs[idx].component_type == 6u);
                        os << "if (" << EmitLaneActiveExpr(ctx) << ") { output.out" << idx << " = "
                           << pack_for_elem(outs[idx], clamp_mrt) << "; }\n";
                    }
                }
                handled = true;
            } else {
                handled = true;
            }
            break;
        }

        default:
            break;
    }

    if (!handled) {
        dt.Drop(ins, (ins.encoding == InstEncoding::Unknown) ? "Unknown encoding/opcode" : "Unhandled instruction");
    }
    return handled;
}

std::string FormatBranchCondExpr(const EmitCtx& ctx, BranchCondKind cond) {
    switch (cond) {
        case BranchCondKind::SccZero: return "scc == 0u";
        case BranchCondKind::SccNonZero: return "scc != 0u";
        case BranchCondKind::VccZero:
            return ctx.is_wave32 ? "vcc_lo == 0u" : "(vcc_lo | vcc_hi) == 0u";
        case BranchCondKind::VccNonZero:
            return ctx.is_wave32 ? "vcc_lo != 0u" : "(vcc_lo | vcc_hi) != 0u";
        case BranchCondKind::ExecZero:
            return ctx.is_wave32 ? "exec_lo == 0u" : "(exec_lo | exec_hi) == 0u";
        case BranchCondKind::ExecNonZero:
            return ctx.is_wave32 ? "exec_lo != 0u" : "(exec_lo | exec_hi) != 0u";
        default:
            return "true";
    }
}

} // namespace

EmittedHlsl EmitHlslFromSsa(const ParsedShaderContainer& container,
                            const SsaProgram& ssa,
                            std::uint32_t max_sm_minor,
                            std::span<const std::uint32_t> omitted_outputs) noexcept {
    EmittedHlsl res{};
    const ShaderStage stage = (container.stage != ShaderStage::Unknown) ? container.stage : ssa.stage;
    res.stage = (stage == ShaderStage::Unknown) ? ShaderStage::Compute : stage;
    switch (res.stage) {
        case ShaderStage::Vertex: res.entry_point = "VSMain"; break;
        case ShaderStage::Pixel: res.entry_point = "PSMain"; break;
        case ShaderStage::Geometry: res.entry_point = "GSMain"; break;
        case ShaderStage::Hull: res.entry_point = "HSMain"; break;
        case ShaderStage::Domain: res.entry_point = "DSMain"; break;
        case ShaderStage::Mesh: res.entry_point = "MSMain"; break;
        case ShaderStage::Amplification: res.entry_point = "ASMain"; break;
        default: res.entry_point = "CSMain"; break;
    }

    const bool mesh = res.stage == ShaderStage::Mesh;
    if (res.stage == ShaderStage::Amplification || (mesh &&
        (ssa.blocks.empty() || container.outputs.empty() || container.mesh_payload_bytes ||
         !container.mesh_max_vertices || container.mesh_max_vertices > 256 ||
         !container.mesh_max_primitives || container.mesh_max_primitives > 256 ||
         (container.mesh_topology != 1 && container.mesh_topology != 2)))) {
        res.first_drop_reason = "Unsupported mesh/amplification payload or output declaration";
        for (const auto& block : ssa.blocks) res.dropped_instructions += static_cast<UINT>(block.insts.size());
        return res;
    }

    const Wave64AnalysisResult w64 = ClassifyWave64Dependency(container, ssa);

    std::vector<SignatureElement> inputs = container.inputs;
    std::vector<SignatureElement> outputs = container.outputs;
    if (res.stage == ShaderStage::Vertex && outputs.empty()) {
        SignatureElement pos{};
        pos.semantic_name = "SV_Position";
        pos.system_value = 1u;
        pos.component_type = 3u;
        pos.mask = 0x0Fu;
        outputs.push_back(pos);
    } else if (res.stage == ShaderStage::Pixel && outputs.empty() && !ssa.exports_mrtz) {
        SignatureElement rt{};
        rt.semantic_name = "SV_Target";
        rt.system_value = 64u;
        rt.component_type = 3u;
        rt.mask = 0x0Fu;
        outputs.push_back(rt);
    }
    if (res.stage == ShaderStage::Pixel && ssa.exports_mrtz) {
        bool has_depth_out = false;
        for (const auto& o : outputs) {
            if (IsDepthSemantic(UpperAscii(ResolveSemantic(o, false, res.stage)))) {
                has_depth_out = true;
                break;
            }
        }
        if (!has_depth_out) {
            SignatureElement dp{};
            dp.semantic_name = "SV_Depth";
            dp.system_value = 65u;
            dp.component_type = 3u;
            dp.mask = 0x01u;
            dp.rw_mask = 0x01u;
            outputs.push_back(dp);
        }
    }

    std::ostringstream os;
    os << "// Strukturiertes HLSL (Phase C / PKT-17) aus gfx10-ISA (" << ContainerKindName(container.kind);
    if (!container.root_abi.debug_entry_name.empty()) {
        os << " :: " << container.root_abi.debug_entry_name;
    }
    os << ")\n";

    EmitCtx ctx{};
    ctx.stage = res.stage;
    ctx.uses_lds = ssa.uses_lds;
    ctx.max_sm_minor = max_sm_minor;
    ctx.is_wave32 = w64.container_is_native_wave32;
    ctx.is_class_c = (res.stage == ShaderStage::Compute &&
                      w64.dep_class == Wave64DependencyClass::RequiresDualWarpBridge);
    ctx.is_multi_vw64_sync = (ctx.is_class_c && w64.virtual_wave64_count > 1u &&
                              !(w64.serial_independent_waves && max_sm_minor >= 6u));
    ctx.has_spilled_user_data = (container.root_abi.has_spilled_user_data && max_sm_minor >= 6u);
    ctx.exec_is_const_all = (!ssa.modifies_exec && !ctx.is_class_c &&
                             !(container.root_abi.has_fssm_abi && max_sm_minor >= 6u && res.stage == ShaderStage::Compute));
    ctx.inject_lds_raw_barriers = w64.inject_lds_raw_barriers;
    ctx.lds_dwords = (std::max<std::uint32_t>)(1u, w64.required_lds_dwords);
    ctx.split_wave_single_half = !ctx.is_wave32 &&
        w64.orig_threads[0] * w64.orig_threads[1] * w64.orig_threads[2] <= 32u;

    for (const auto& b : ssa.blocks) {
        if (b.has_sbarrier) ctx.has_any_barrier = true;
        for (const auto& si : b.insts) {
            if (si.isa && WritesGlobalMemory(*si.isa)) ctx.writes_global_memory = true;
        }
    }
    if (ctx.is_class_c || ctx.inject_lds_raw_barriers) ctx.has_any_barrier = true;

    std::vector<DeclResourceInfo> decl_resources;
    decl_resources.reserve(container.resources.size() + container.root_abi.root_constants.size() + 4u);

    auto find_table_stride = [&](std::uint32_t rclass, std::uint32_t sp, std::uint32_t reg) noexcept -> std::uint32_t {
        for (const auto& tb : container.root_abi.table_bindings) {
            if (tb.rsrc_class == rclass && tb.register_space == sp && tb.shader_register == reg && tb.stride_or_dim >= 4u) {
                return tb.stride_or_dim;
            }
        }
        return 4u;
    };

    const bool use_heap_indexed_tables =
        container.root_abi.has_fssm_abi && container.root_abi.has_meta_section && !container.has_rts0 && max_sm_minor >= 6u;

    if (ctx.has_spilled_user_data) {
        // Spilled user-data compute shaders load root parameters via _xsx_user_spill (t997, space31)
        // and access all buffer memory through _xsx_va_dir (t998, space31).
    } else if (use_heap_indexed_tables) {
        // Auf Xbox Series X (Scarlett) teilen PSOs minimale RootSignatures (z. B. RS sz=112 mit P0=DescriptorTable, ns=0),
        // waehrend die tatsaechlichen Tabellen-Deskriptoren (dwoff = 0, 8, 16, ...) per s_load_dwordx4/x8 direkt aus
        // ResourceDescriptorHeap[_xsx_tbl_P + slot] und Inline-StaticSamplers aus SamplerDescriptorHeap[2040..2047] kommen.
        // Daher duerfen in HLSL NUR echte Root-Parameter (RootConstants & RootDescriptors) benannte register()-Slots belegen!
        for (std::size_t rd_i = 0; rd_i < container.root_abi.root_descriptors.size(); ++rd_i) {
            const auto& rd = container.root_abi.root_descriptors[rd_i];
            if (rd.kind == ScarlettRootDescKind::RootCbv) {
                if (FindDeclResource(decl_resources, 0x002u, rd.register_space, rd.shader_register) < 0) {
                    const std::string arr_nm = "root_cb_data_" + std::to_string(rd_i);
                    os << "cbuffer root_cb_" << rd_i << " : register(b" << rd.shader_register << ", space"
                       << rd.register_space << ") { uint4 " << arr_nm << "[256]; };\n";
                    decl_resources.push_back({arr_nm, PsvResourceType::Cbv, 13u, rd.register_space, rd.shader_register, 4u, false, 0u});
                }
            } else if (rd.kind == ScarlettRootDescKind::RootSrv) {
                if (FindDeclResource(decl_resources, 0x100u, rd.register_space, rd.shader_register) < 0) {
                    const std::string nm = "root_srv_" + std::to_string(rd_i);
                    os << "ByteAddressBuffer " << nm << " : register(t" << rd.shader_register << ", space" << rd.register_space << ");\n";
                    decl_resources.push_back({nm, PsvResourceType::SrvRaw, 11u, rd.register_space, rd.shader_register, 4u, false, 0u});
                }
            } else if (rd.kind == ScarlettRootDescKind::RootUav) {
                if (FindDeclResource(decl_resources, 0x303u, rd.register_space, rd.shader_register) < 0) {
                    const std::string nm = "root_uav_" + std::to_string(rd_i);
                    os << "RWByteAddressBuffer " << nm << " : register(u" << rd.shader_register << ", space" << rd.register_space << ");\n";
                    decl_resources.push_back({nm, PsvResourceType::UavRaw, 11u, rd.register_space, rd.shader_register, 4u, false, 0u});
                }
            }
        }
    } else {
        for (std::size_t i = 0; i < container.resources.size(); ++i) {
            const auto& r = container.resources[i];
            const auto rt = static_cast<PsvResourceType>(r.res_type);
            const std::uint32_t reg = r.lower_bound;
            const std::uint32_t sp = r.space;
            if (rt == PsvResourceType::Cbv) {
                if (const auto* rc = container.root_abi.FindRootConstantByReg(sp, reg)) {
                    const std::string pfx = "rc_s" + std::to_string(sp) + "_b" + std::to_string(reg) + "_";
                    os << "cbuffer cb_rc_psv_" << i << " : register(b" << reg << ", space" << sp << ") {";
                    for (std::uint32_t d = 0u; d < rc->num_dwords; ++d) {
                        os << " uint " << pfx << d << ";";
                    }
                    os << " };\n";
                    decl_resources.push_back({pfx, rt, r.res_kind, sp, reg, 4u, true, rc->num_dwords});
                } else {
                    const std::string arr_nm = "cb_data_" + std::to_string(i);
                    os << "cbuffer cb_" << i << " : register(b" << reg << ", space" << sp << ") { uint4 " << arr_nm << "[256]; };\n";
                    decl_resources.push_back({arr_nm, rt, r.res_kind, sp, reg, 4u, false, 0u});
                }
            } else if (rt == PsvResourceType::Sampler) {
                const bool is_cmp = (r.res_flags & 1u) != 0u;
                const std::string nm = "samp_" + std::to_string(i);
                if (is_cmp) {
                    if (ctx.cmp_samp_name.empty()) ctx.cmp_samp_name = nm;
                    os << "SamplerComparisonState " << nm << " : register(s" << reg << ", space" << sp << ");\n";
                } else {
                    if (ctx.samp_name.empty()) ctx.samp_name = nm;
                    os << "SamplerState " << nm << " : register(s" << reg << ", space" << sp << ");\n";
                }
                decl_resources.push_back({nm, rt, r.res_kind, sp, reg, 4u, false, 0u});
            } else if (rt == PsvResourceType::SrvRaw || rt == PsvResourceType::SrvStructured) {
                const std::string nm = (reg == 0u && sp == 0u && !ctx.has_srv_t0) ? "g_srv0" : ("srv_" + std::to_string(i));
                if (reg == 0u && sp == 0u) ctx.has_srv_t0 = true;
                os << "ByteAddressBuffer " << nm << " : register(t" << reg << ", space" << sp << ");\n";
                const std::uint32_t bstride = (rt == PsvResourceType::SrvStructured) ? find_table_stride(0x300u, sp, reg) : 4u;
                decl_resources.push_back({nm, rt, r.res_kind, sp, reg, bstride, false, 0u});
            } else if (rt == PsvResourceType::SrvTyped) {
                const std::string nm = "srv_tex_" + std::to_string(i);
                if (reg == 0u && sp == 0u) ctx.has_srv_t0 = true;
                const char* ty = "Texture2D<float4>";
                if (r.res_kind == 1u) ty = "Texture1D<float4>";
                else if (r.res_kind == 3u) ty = "Texture2DMS<float4>";
                else if (r.res_kind == 4u) ty = "Texture3D<float4>";
                else if (r.res_kind == 5u) ty = "TextureCube<float4>";
                else if (r.res_kind == 6u) ty = "Texture1DArray<float4>";
                else if (r.res_kind == 7u) ty = "Texture2DArray<float4>";
                else if (r.res_kind == 8u) ty = "Texture2DMSArray<float4>";
                else if (r.res_kind == 9u) ty = "TextureCubeArray<float4>";
                else if (r.res_kind == 10u) ty = "Buffer<float4>";
                if (ctx.default_tex_name.empty() && r.res_kind != 10u) {
                    ctx.default_tex_name = nm;
                    ctx.default_tex_kind = (r.res_kind == 0u) ? 2u : r.res_kind;
                }
                os << ty << " " << nm << " : register(t" << reg << ", space" << sp << ");\n";
                decl_resources.push_back({nm, rt, (r.res_kind == 0u) ? 2u : r.res_kind, sp, reg, 4u, false, 0u});
            } else if (rt == PsvResourceType::UavRaw || rt == PsvResourceType::UavStructured ||
                       rt == PsvResourceType::UavStructuredWithCounter) {
                const std::string nm = (reg == 0u && sp == 0u && !ctx.has_uav_u0) ? "g_uav0" : ("uav_" + std::to_string(i));
                if (reg == 0u && sp == 0u) ctx.has_uav_u0 = true;
                os << "RWByteAddressBuffer " << nm << " : register(u" << reg << ", space" << sp << ");\n";
                const std::uint32_t bstride = (rt != PsvResourceType::UavRaw) ? find_table_stride(0x303u, sp, reg) : 4u;
                decl_resources.push_back({nm, rt, r.res_kind, sp, reg, bstride, false, 0u});
            } else if (rt == PsvResourceType::UavTyped) {
                const std::string nm = "uav_tex_" + std::to_string(i);
                const char* ty = "RWTexture2D<float4>";
                if (r.res_kind == 1u) ty = "RWTexture1D<float4>";
                else if (r.res_kind == 4u) ty = "RWTexture3D<float4>";
                else if (r.res_kind == 6u) ty = "RWTexture1DArray<float4>";
                else if (r.res_kind == 7u || r.res_kind == 5u || r.res_kind == 9u) ty = "RWTexture2DArray<float4>";
                else if (r.res_kind == 10u) ty = "RWBuffer<float4>";
                os << ty << " " << nm << " : register(u" << reg << ", space" << sp << ");\n";
                decl_resources.push_back({nm, rt, (r.res_kind == 0u) ? 2u : r.res_kind, sp, reg, 4u, false, 0u});
            }
        }
    }

    for (std::size_t rc_i = 0; !ctx.has_spilled_user_data && rc_i < container.root_abi.root_constants.size(); ++rc_i) {
        const auto& rc = container.root_abi.root_constants[rc_i];
        if (FindDeclResource(decl_resources, 0x002u, rc.register_space, rc.shader_register) < 0) {
            const std::string pfx = "rc_s" + std::to_string(rc.register_space) + "_b" + std::to_string(rc.shader_register) + "_";
            os << "cbuffer cb_rc_" << rc_i << " : register(b" << rc.shader_register << ", space"
               << rc.register_space << ") {";
            for (std::uint32_t d = 0u; d < rc.num_dwords; ++d) {
                os << " uint " << pfx << d << ";";
            }
            os << " };\n";
            decl_resources.push_back({pfx, PsvResourceType::Cbv, 13u, rc.register_space, rc.shader_register, 4u, true, rc.num_dwords});
        }
    }

    // Deklariere _xsx_root_tables (b999, space31) fuer alle Heap-Indexed-Tabellen bzw. dynamischen SMEM-Loads.
    // PKT-33 (RA P0-04): scalar loads of untracked addresses read title memory through _xsx_va_dir as well.
    const bool any_scalar_load = std::any_of(ssa.blocks.begin(), ssa.blocks.end(), [](const SsaBlock& b) {
        return std::any_of(b.insts.begin(), b.insts.end(), [](const SsaInst& si) {
            return si.isa && si.isa->encoding == InstEncoding::Smem && si.isa->opcode <= 12u;
        });
    });
    ctx.has_fssm_va_dir = (container.root_abi.has_fssm_abi && max_sm_minor >= 6u &&
                           (ssa.uses_bvh_op || ssa.uses_global_load || ctx.has_spilled_user_data || any_scalar_load));
    if (container.root_abi.has_fssm_abi && max_sm_minor >= 6u)
        os << "ByteAddressBuffer _xsx_raw_offsets : register(t999, space31);\n";
    if (ctx.has_fssm_va_dir)
        os << "ByteAddressBuffer _xsx_va_dir : register(t998, space31);\n";
    if (ctx.has_spilled_user_data)
        os << "ByteAddressBuffer _xsx_user_spill : register(t997, space31);\n";
    const bool emit_dispatch_meta = (container.root_abi.has_fssm_abi && max_sm_minor >= 6u && res.stage == ShaderStage::Compute);
    if (emit_dispatch_meta) {
        os << "cbuffer _xsx_dispatch_meta : register(b998, space31) { uint _xsx_group_fold_stride; uint _xsx_group_fold_orig_x; uint _xsx_dispatch_threads_x; uint _xsx_group_fold_pad1; };\n";
    }
    bool needs_synth_root_tables = !ctx.has_spilled_user_data && use_heap_indexed_tables && !container.root_abi.root_tables.empty();
    if (!needs_synth_root_tables && container.root_abi.has_fssm_abi && max_sm_minor >= 6u && !container.root_abi.root_tables.empty()) {
        for (const auto& blk : ssa.blocks) {
            for (const auto& si : blk.insts) {
                if (!si.isa || si.isa->encoding != InstEncoding::Smem) continue;
                if (si.isa->opcode != 2u && si.isa->opcode != 3u) continue;
                if (si.isa->smem_soffset < 106u) {
                    needs_synth_root_tables = true;
                    break;
                }
                bool matched_any_rsrc = false;
                for (const auto& tb : container.root_abi.table_bindings) {
                    if (tb.table_dword_offset == si.isa->smem_imm_offset / 4u) {
                        matched_any_rsrc = true;
                        break;
                    }
                }
                if (!matched_any_rsrc) {
                    needs_synth_root_tables = true;
                    break;
                }
            }
            if (needs_synth_root_tables) break;
        }
    }

    std::int32_t max_synth_tbl_root = -1;
    if (needs_synth_root_tables) {
        for (const auto& rt : container.root_abi.root_tables) {
            if (rt.root_param_index < 64u) {
                max_synth_tbl_root = (std::max)(max_synth_tbl_root, static_cast<std::int32_t>(rt.root_param_index));
            }
        }
        if (max_synth_tbl_root >= 0) {
            os << "cbuffer _xsx_root_tables : register(b999, space31) {";
            for (std::int32_t t = 0; t <= max_synth_tbl_root; ++t) {
                os << " uint _xsx_tbl_" << t << ";";
            }
            os << " };\n";
        }
    }

    if (!ctx.has_uav_u0 && !container.root_abi.has_fssm_abi &&
        (ssa.uses_buffer_store || res.stage == ShaderStage::Compute)) {
        ctx.has_uav_u0 = true;
        os << "RWByteAddressBuffer g_uav0 : register(u0);\n";
        decl_resources.push_back({"g_uav0", PsvResourceType::UavRaw, 11u, 0u, 0u});
    }
    if (!ctx.has_srv_t0 && !container.root_abi.has_fssm_abi &&
        (ssa.uses_buffer_load || ssa.uses_bvh_op || ssa.uses_global_load)) {
        ctx.has_srv_t0 = true;
        os << "ByteAddressBuffer g_srv0 : register(t0);\n";
        decl_resources.push_back({"g_srv0", PsvResourceType::SrvRaw, 11u, 0u, 0u});
    }
    if (ssa.uses_image_op && !container.root_abi.has_fssm_abi) {
        if (ctx.default_tex_name.empty()) {
            ctx.default_tex_name = "g_tex0";
            ctx.default_tex_kind = 2u;
            os << "Texture2D<float4> g_tex0 : register(t1);\n";
            decl_resources.push_back({"g_tex0", PsvResourceType::SrvTyped, 2u, 0u, 1u});
        }
        if (ctx.samp_name.empty()) {
            ctx.samp_name = "g_samp0";
            os << "SamplerState g_samp0 : register(s0);\n";
            decl_resources.push_back({"g_samp0", PsvResourceType::Sampler, 14u, 0u, 0u});
        }
    }

    // s_getpc_b64 Inline-Konstantenpool als kompaktes static const uint Array emittieren
    if (ssa.uses_getpc && ssa.code_end_dword < container.rdna2_words.size()) {
        ctx.has_code_pool = true;
        ctx.code_pool_base_dw = ssa.code_end_dword;
        ctx.code_pool_count = static_cast<std::uint32_t>(container.rdna2_words.size() - ssa.code_end_dword);
        os << "static const uint kCodePool[" << ctx.code_pool_count << "] = {";
        for (std::uint32_t i = 0u; i < ctx.code_pool_count; ++i) {
            if (i > 0u) os << ", ";
            char hex[16]{};
            std::snprintf(hex, sizeof(hex), "0x%08Xu", container.rdna2_words[ssa.code_end_dword + i]);
            os << hex;
        }
        os << "};\n";
    }

    bool lds_exceeds_host = false;
    std::uint32_t lds_borrow_base = UINT32_MAX;
    if ((ssa.uses_lds || w64.required_lds_dwords > 0u) && res.stage == ShaderStage::Compute) {
        // Host groupshared memory is D3D12_CS_TGSM_REGISTER_COUNT (8192) dwords. The guest LDS keeps its
        // exact size; a guest LDS larger than that cannot run here.
        std::uint32_t bridge_dw = 0u;
        std::uint32_t borrow_dw = 0u;
        if (ctx.is_class_c) {
            const bool serial = w64.serial_independent_waves && max_sm_minor >= 6u;
            const std::uint32_t max_vw = serial ? 1u : (std::max<std::uint32_t>)(1u, w64.virtual_wave64_count);
            bridge_dw = 4u * max_vw + (ssa.uses_ds_bpermute ? 64u * max_vw : 0u);
            borrow_dw = 2u * max_vw + (ssa.uses_ds_bpermute ? 64u * max_vw : 0u);
        }
        if (ctx.lds_dwords > 8192u) {
            lds_exceeds_host = true;
        } else if (static_cast<std::uint64_t>(ctx.lds_dwords) + bridge_dw > 8192u) {
            // PKT-33 (W-01): the guest LDS fits, the wave64 bridge mailboxes beside it do not
            // (CS_ComputeHitDetectionSkinnedResults: 32 KiB guest LDS, 1,024 threads). The bridge borrows the top
            // guest LDS dwords and restores them (EmitRdna2HlslRuntimeHelpers). Before, the program was refused.
            if (borrow_dw <= ctx.lds_dwords) lds_borrow_base = ctx.lds_dwords - borrow_dw;
            else lds_exceeds_host = true;
        }
    }

    if ((ssa.uses_lds || w64.required_lds_dwords > 0u) && (res.stage == ShaderStage::Compute || mesh)) {
        os << "groupshared uint g_lds[" << ctx.lds_dwords << "];\n";
    }

    std::ostringstream runtime_helpers;
    EmitRdna2HlslRuntimeHelpers(runtime_helpers, res.stage, w64, max_sm_minor, ssa.uses_ds_bpermute, ssa.uses_bvh_op,
                                lds_borrow_base, NetShaderId(container.rdna2_words));
    os << kRuntimeHelperSentinel;

    // Sortierte Attribut-/Parameter-Tabellen fuer VS (EXP param0..31) & PS (VINTRP attr0..31 + SPI_PS_INPUT_ADDR)
    if ((res.stage == ShaderStage::Vertex || mesh) && !container.root_abi.export_to_osg_reg.empty()) {
        ctx.vs_param_regs.assign(container.root_abi.export_to_osg_reg.begin(), container.root_abi.export_to_osg_reg.end());
    } else if (res.stage == ShaderStage::Vertex || mesh) {
        for (const auto& o : container.outputs) {
            if (UpperAscii(ResolveSemantic(o, false, res.stage)) != "SV_POSITION") {
                if (std::find(ctx.vs_param_regs.begin(), ctx.vs_param_regs.end(), o.register_index) == ctx.vs_param_regs.end()) {
                    ctx.vs_param_regs.push_back(o.register_index);
                }
            }
        }
        std::sort(ctx.vs_param_regs.begin(), ctx.vs_param_regs.end());
    }
    if (!omitted_outputs.empty() && (res.stage == ShaderStage::Vertex || mesh)) {
        std::vector<std::uint32_t> sorted_omit(omitted_outputs.begin(), omitted_outputs.end());
        std::sort(sorted_omit.begin(), sorted_omit.end());
        sorted_omit.erase(std::unique(sorted_omit.begin(), sorted_omit.end()), sorted_omit.end());
        for (auto it = sorted_omit.rbegin(); it != sorted_omit.rend(); ++it) {
            if (*it < outputs.size()) {
                outputs.erase(outputs.begin() + static_cast<std::ptrdiff_t>(*it));
            }
        }
    }

    SpiPsInputLayout spi_ps{};
    int ps_sv_pos_idx = -1;
    int ps_sv_ff_idx = -1;
    int ps_sv_cov_idx = -1;
    if (res.stage == ShaderStage::Pixel) {
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const std::string up = UpperAscii(ResolveSemantic(inputs[i], true, res.stage));
            if (up == "SV_POSITION") ps_sv_pos_idx = static_cast<int>(i);
            else if (up == "SV_ISFRONTFACE") ps_sv_ff_idx = static_cast<int>(i);
            else if (up == "SV_COVERAGE") ps_sv_cov_idx = static_cast<int>(i);
        }
        if (!container.root_abi.ps_attr_to_isg_reg.empty()) {
            for (const std::uint8_t r : container.root_abi.ps_attr_to_isg_reg) {
                ctx.ps_attr_regs.push_back(r);
            }
        } else {
            for (const auto& in_el : inputs) {
                const std::string up = UpperAscii(ResolveSemantic(in_el, true, res.stage));
                if (up != "SV_POSITION" && up != "SV_ISFRONTFACE" && up != "SV_COVERAGE") {
                    if (std::find(ctx.ps_attr_regs.begin(), ctx.ps_attr_regs.end(), in_el.register_index) ==
                        ctx.ps_attr_regs.end()) {
                        ctx.ps_attr_regs.push_back(in_el.register_index);
                    }
                }
            }
            std::sort(ctx.ps_attr_regs.begin(), ctx.ps_attr_regs.end());
        }
        std::uint32_t eff_spi_addr = container.root_abi.spi_ps_input_addr;
        if (!container.root_abi.has_fssm_abi && eff_spi_addr == 0u) {
            eff_spi_addr = 0x0002u;
            if (ps_sv_pos_idx >= 0) eff_spi_addr |= 0x0F00u;
            if (ps_sv_ff_idx >= 0) eff_spi_addr |= 0x1000u;
            if (ps_sv_cov_idx >= 0) eff_spi_addr |= 0x4000u;
        }
        spi_ps = ComputeSpiPsInputLayout(eff_spi_addr);
    }

    const bool conservative_depth = res.stage == ShaderStage::Pixel &&
        std::any_of(outputs.begin(), outputs.end(), [&](const SignatureElement& el) {
            const auto sem = UpperAscii(ResolveSemantic(el, false, res.stage));
            return sem == "SV_DEPTHGREATEREQUAL" || sem == "SV_DEPTHLESSEQUAL";
        });
    bool has_sv_vertex_id = false;
    bool has_sv_instance_id = false;
    const bool ps_needs_auto_pos = (res.stage == ShaderStage::Pixel && ps_sv_pos_idx < 0 &&
                                    (spi_ps.pos_vgpr[0] >= 0 || spi_ps.pos_vgpr[1] >= 0 ||
                                     spi_ps.pos_vgpr[2] >= 0 || spi_ps.pos_vgpr[3] >= 0));
    const bool ps_needs_auto_ff = (res.stage == ShaderStage::Pixel && ps_sv_ff_idx < 0 && spi_ps.front_face_vgpr >= 0);
    const bool ps_needs_auto_cov = (res.stage == ShaderStage::Pixel && ps_sv_cov_idx < 0 && spi_ps.sample_cov_vgpr >= 0);

    if (res.stage != ShaderStage::Compute) {
        os << "struct VSIn {\n";
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const std::string sem = ResolveSemantic(inputs[i], true, res.stage);
            const std::string up = UpperAscii(sem);
            if (up == "SV_VERTEXID") has_sv_vertex_id = true;
            if (up == "SV_INSTANCEID") has_sv_instance_id = true;

            const char* interp_qual = (conservative_depth && up == "SV_POSITION") ?
                (inputs[i].interp_mode == 7 ? "noperspective sample " : "noperspective centroid ") : "";
            if (res.stage == ShaderStage::Pixel &&
                up != "SV_POSITION" && up != "SV_ISFRONTFACE" && up != "SV_COVERAGE") {
                bool is_vintrp_flat = false;
                for (std::size_t a = 0; a < ctx.ps_attr_regs.size() && a < 32u; ++a) {
                    if (ctx.ps_attr_regs[a] == inputs[i].register_index) {
                        const std::uint32_t bit = (1u << static_cast<std::uint32_t>(a));
                        if ((ssa.vintrp_flat_attr_mask & bit) != 0u && (ssa.vintrp_persp_attr_mask & bit) == 0u) {
                            is_vintrp_flat = true;
                        }
                    }
                }
                if (inputs[i].component_type != 3u || inputs[i].interp_mode == 1u ||
                    (inputs[i].interp_mode == 0u && is_vintrp_flat)) {
                    interp_qual = "nointerpolation ";
                } else if (inputs[i].interp_mode == 3u) {
                    interp_qual = "centroid ";
                } else if (inputs[i].interp_mode == 4u) {
                    interp_qual = "noperspective ";
                } else if (inputs[i].interp_mode == 5u) {
                    interp_qual = "noperspective centroid ";
                } else if (inputs[i].interp_mode == 6u) {
                    interp_qual = "sample ";
                } else if (inputs[i].interp_mode == 7u) {
                    interp_qual = "noperspective sample ";
                }
            }

            if (up == "SV_ISFRONTFACE") {
                os << "    bool in" << i << " : SV_IsFrontFace;\n";
                continue;
            }
            if (inputs[i].packed_half_varying) interp_qual = "nointerpolation ";
            os << "    " << interp_qual << HlslVectorType(inputs[i].NativeType(), inputs[i].NativeMask()) << " in" << i
               << " : " << sem;
            if (up != "SV_VERTEXID" && up != "SV_INSTANCEID" &&
                up != "SV_POSITION" && up != "SV_ISFRONTFACE" && up != "SV_COVERAGE") {
                os << inputs[i].semantic_index;
            }
            os << ";\n";
        }
        if (res.stage == ShaderStage::Vertex) {
            if (!has_sv_vertex_id) os << "    uint _auto_vid : SV_VertexID;\n";
            if (!has_sv_instance_id) os << "    uint _auto_iid : SV_InstanceID;\n";
        } else if (res.stage == ShaderStage::Pixel) {
            if (ps_needs_auto_pos) os << (conservative_depth ? "    noperspective centroid " : "    ") << "float4 _auto_svpos : SV_Position;\n";
            if (ssa.uses_half_interp) {
                bool sample_index = false;
                for (unsigned mode = 0; mode < 2; ++mode) {
                    const auto& regs = spi_ps.bary_vgpr[mode];
                    if (regs[0] < 0 && regs[1] < 0 && regs[2] < 0) continue;
                    const bool sample_only = regs[0] >= 0 && regs[1] < 0 && regs[2] < 0;
                    const bool centroid_only = regs[2] >= 0 && regs[0] < 0 && regs[1] < 0;
                    sample_index |= regs[0] >= 0 && !sample_only;
                    os << "    " << (mode ? "noperspective " : "") <<
                        (sample_only ? "sample " : centroid_only ? "centroid " : "") <<
                        "float3 _bary" << mode << " : SV_Barycentrics" << mode << ";\n";
                }
                if (sample_index) os << "    uint _bary_sample : SV_SampleIndex;\n";
            }
            if (ps_needs_auto_ff) os << "    bool _auto_ff : SV_IsFrontFace;\n";
            if (ps_needs_auto_cov) os << "    uint _auto_cov : SV_Coverage;\n";
        }
        os << "};\n";

        if (!outputs.empty()) {
            os << "struct PSOut {\n";
            for (std::size_t i = 0; i < outputs.size(); ++i) {
                const std::string sem = ResolveSemantic(outputs[i], false, res.stage);
                const std::string up = UpperAscii(sem);
                const char* out_qual = "";
                if ((res.stage == ShaderStage::Vertex || mesh) && up != "SV_POSITION" && !IsDepthSemantic(up)) {
                    if (outputs[i].component_type != 3u || outputs[i].interp_mode == 1u) {
                        out_qual = "nointerpolation ";
                    } else if (outputs[i].interp_mode == 3u) {
                        out_qual = "centroid ";
                    } else if (outputs[i].interp_mode == 4u) {
                        out_qual = "noperspective ";
                    } else if (outputs[i].interp_mode == 5u) {
                        out_qual = "noperspective centroid ";
                    } else if (outputs[i].interp_mode == 6u) {
                        out_qual = "sample ";
                    } else if (outputs[i].interp_mode == 7u) {
                        out_qual = "noperspective sample ";
                    }
                }
                if (outputs[i].packed_half_varying) out_qual = "nointerpolation ";
                os << "    " << out_qual << HlslVectorType(outputs[i].NativeType(), outputs[i].NativeMask()) << " out" << i
                   << " : " << sem;
                if (up != "SV_POSITION" && !IsDepthSemantic(up)) {
                    os << outputs[i].semantic_index;
                }
                os << ";\n";
            }
            os << "};\n";
        }
    }

    std::uint32_t max_stage_in_v = 16u;
    if (res.stage == ShaderStage::Vertex) {
        for (const auto& in_el : inputs) {
            max_stage_in_v = (std::max<std::uint32_t>)(max_stage_in_v, 4u + (in_el.register_index + 1u) * 4u);
        }
    } else if (res.stage == ShaderStage::Pixel) {
        max_stage_in_v = (std::max<std::uint32_t>)(max_stage_in_v, spi_ps.total_vgprs);
        if (!container.root_abi.has_fssm_abi && !ssa.uses_vintrp) {
            for (const auto& in_el : inputs) {
                max_stage_in_v = (std::max<std::uint32_t>)(max_stage_in_v, (in_el.register_index + 1u) * 4u);
            }
        }
    }
    ctx.max_s = (std::min<std::uint32_t>)(
        106u, (std::max<std::uint32_t>)((std::max<std::uint32_t>)(ssa.max_sgpr_used, container.root_abi.max_abi_sgpr_used), 16u));
    ctx.max_v = (std::min<std::uint32_t>)(256u, (std::max<std::uint32_t>)(ssa.max_vgpr_used, max_stage_in_v));
    ctx.container = &container;
    ctx.decl_resources = &decl_resources;
    ctx.inputs = &inputs;
    ctx.outputs = &outputs;

    if (res.stage == ShaderStage::Compute) {
        // Auf NVIDIA RTX 4080 NIEMALS [WaveSize(64)], sondern [WaveSize(32)] fuer Klasse B & C (SM 6.6+)!
        if (w64.serial_independent_waves && max_sm_minor >= 6u) {
            os << "void _xsx_compute_wave(uint3 dtid, uint3 gtid, uint3 gid, uint gidx) {\n";
        } else {
            if (max_sm_minor >= 6u && w64.dep_class != Wave64DependencyClass::WaveSizeIndependent)
                os << "[WaveSize(32)]\n";
            os << "[numthreads(" << w64.emitted_threads[0] << ", " << w64.emitted_threads[1] << ", " << w64.emitted_threads[2] << ")]\n";
            os << "void " << res.entry_point << "(uint3 dtid : SV_DispatchThreadID, "
               << "uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gidx : SV_GroupIndex) {\n";
        }
    } else if (mesh) {
        os << "groupshared uint _xsx_mesh_count;\n"
           << "PSOut _xsx_mesh_body(uint3 gid, uint gidx, out uint _xsx_primitive) {\n"
           << "    _xsx_primitive = 0x80000000u; PSOut output = (PSOut)0;\n";
    } else {
        const std::string ret_ty = outputs.empty() ? "void" : "PSOut";
        const bool has_vsin = !inputs.empty() || res.stage == ShaderStage::Vertex ||
                              ps_needs_auto_pos || ps_needs_auto_ff || ps_needs_auto_cov;
        os << ret_ty << " " << res.entry_point << "(" << (has_vsin ? "VSIn input" : "") << ") {\n";
        if (!outputs.empty()) {
            os << "    PSOut output;\n";
            for (std::size_t i = 0; i < outputs.size(); ++i) {
                const bool is_pos = UpperAscii(ResolveSemantic(outputs[i], false, res.stage)) == "SV_POSITION";
                os << "    output.out" << i << " = " << DefaultInitExpr(outputs[i], is_pos) << ";\n";
            }
        }
    }

    // Echte Skalarvariablen statt uint s[] / uint v[] Arrays (verhindert jedes lokale Array-Spilling in DXC!)
    os << "    uint ";
    for (std::uint32_t i = 0u; i < ctx.max_s; ++i) {
        if (i > 0u) os << ", ";
        os << "s" << i << " = 0u";
    }
    os << ";\n    uint ";
    for (std::uint32_t i = 0u; i < ctx.max_v; ++i) {
        if (i > 0u) os << ", ";
        os << "v" << i << " = 0u";
    }
    os << ";\n";
    os << "    uint scc = 0u, vcc_lo = 0u, vcc_hi = 0u, exec_lo = 0xFFFFFFFFu, exec_hi = "
       << (ctx.is_wave32 ? "0u" : "0xFFFFFFFFu") << ", m0 = 0u;\n";
    if (res.stage == ShaderStage::Compute && emit_dispatch_meta) {
        if (!(w64.serial_independent_waves && max_sm_minor >= 6u)) {
            os << "    if (_xsx_group_fold_stride != 0u) {\n"
               << "        uint _lin_x = gid.x + (gid.y % _xsx_group_fold_stride) * 32768u;\n"
               << "        gid.y = gid.y / _xsx_group_fold_stride;\n"
               << "        gid.x = _lin_x;\n"
               << "        if (gid.x >= _xsx_group_fold_orig_x) return;\n"
               << "        dtid = gid * uint3(" << w64.orig_threads[0] << "u, " << w64.orig_threads[1] << "u, "
               << w64.orig_threads[2] << "u) + gtid;\n"
               << "    }\n";
        }
        // PKT-33 (RA P0-01): the bound is in guest thread coordinates (groups x guest numthreads.x). A linearized group
        // (numthreads = tx*ty*tz) has dtid.x = gid.x*(tx*ty*tz) + gidx, so comparing dtid.x switched off 7/8 of the
        // columns of an 8x8 shader. The guest x coordinate is gid.x*tx + gidx % tx.
        const bool linearized = !(w64.serial_independent_waves && max_sm_minor >= 6u) &&
            (w64.emitted_threads[0] != w64.orig_threads[0] || w64.emitted_threads[1] != w64.orig_threads[1] ||
             w64.emitted_threads[2] != w64.orig_threads[2]);
        const std::string guest_x = linearized
            ? "(gid.x * " + std::to_string(w64.orig_threads[0]) + "u + gidx % " + std::to_string(w64.orig_threads[0]) + "u)"
            : std::string("dtid.x");
        os << "    if (_xsx_dispatch_threads_x != 0u && " << guest_x << " >= _xsx_dispatch_threads_x) { exec_lo = 0u; exec_hi = 0u; }\n";
    }
    if (ctx.is_class_c) {
        os << "    W64Context _w64 = W64_Init(gidx, exec_lo, exec_hi);\n";
        if (ctx.is_multi_vw64_sync) {
            os << "    bool _w64_act = true, _w64_ret = false;\n";
        }
    }

    // RootConstants & DescriptorTable-Basisindizes (tableBase) vorladen
    static const char* const kCompChar[4] = {"x", "y", "z", "w"};
    for (const auto& rc : container.root_abi.root_constants) {
        if (ctx.has_spilled_user_data) break;
        const int r_idx = FindDeclResource(decl_resources, 0x002u, rc.register_space, rc.shader_register);
        if (r_idx >= 0) {
            const auto& rinfo = decl_resources[static_cast<std::size_t>(r_idx)];
            for (std::uint32_t d = 0u; d < rc.num_dwords && (rc.start_sgpr + d) < ctx.max_s; ++d) {
                if (rinfo.is_root_constant) {
                    os << "    s" << (rc.start_sgpr + d) << " = " << rinfo.hlsl_name << d << ";\n";
                } else {
                    os << "    s" << (rc.start_sgpr + d) << " = " << rinfo.hlsl_name << "[" << (d >> 2)
                       << "]." << kCompChar[d & 3u] << ";\n";
                }
            }
        }
    }
    if (max_synth_tbl_root >= 0) {
        for (const auto& rt : container.root_abi.root_tables) {
            if (rt.table_ptr_sgpr < ctx.max_s && static_cast<std::int32_t>(rt.root_param_index) <= max_synth_tbl_root) {
                os << "    s" << rt.table_ptr_sgpr << " = _xsx_tbl_" << rt.root_param_index << ";\n";
            }
        }
    }

    if (res.stage == ShaderStage::Compute) {
        if (!(w64.serial_independent_waves && max_sm_minor >= 6u) &&
            (w64.emitted_threads[0] != w64.orig_threads[0] ||
             w64.emitted_threads[1] != w64.orig_threads[1] ||
             w64.emitted_threads[2] != w64.orig_threads[2])) {
            const std::uint32_t ox = w64.orig_threads[0], oy = w64.orig_threads[1];
            os << "    uint3 _ogtid = uint3(gidx % " << ox << "u, (gidx / " << ox << "u) % " << oy
               << "u, gidx / " << (ox * oy) << "u);\n";
            os << "    uint3 _odtid = gid * uint3(" << ox << "u, " << oy << "u, " << w64.orig_threads[2] << "u) + _ogtid;\n";
            if (container.root_abi.has_fssm_abi) {
                os << "    v0 = _ogtid.x; v1 = _ogtid.y; v2 = _ogtid.z;\n";
            } else {
                os << "    v0 = _odtid.x; v1 = _odtid.y; v2 = _odtid.z;\n";
            }
        } else if (container.root_abi.has_fssm_abi) {
            os << "    v0 = gtid.x; v1 = gtid.y; v2 = gtid.z;\n";
        } else {
            os << "    v0 = dtid.x; v1 = dtid.y; v2 = dtid.z;\n";
        }

        if (container.root_abi.has_fssm_abi) {
            if (container.root_abi.compute_gid_sgpr >= 0) {
                auto gs = static_cast<std::uint32_t>(container.root_abi.compute_gid_sgpr);
                const std::uint8_t tmask = container.root_abi.compute_tgid_mask;
                const char* gcomps[3] = {"gid.x", "gid.y", "gid.z"};
                for (int c = 0; c < 3; ++c) {
                    if ((tmask & (1u << c)) != 0u) {
                        if (gs < ctx.max_s) os << "    s" << gs << " = " << gcomps[c] << ";\n";
                        ++gs;
                    }
                }
            }
        } else {
            os << "    s0 = gid.x; s1 = gid.y; s2 = gid.z;\n";
        }
    } else if (mesh) {
        // Merged ES/GS system inputs on GFX10. Wave number occupies SGPR3[27:24].
        // The Scarlett compiler extracts the flattened group from the upper vertex-ID bits.
        os << "    s3 = (gidx / " << (ctx.is_wave32 ? 32u : 64u) << "u) << 24u;\n"
           << "    v5 = gid.x * " << container.num_threads[0] * container.num_threads[1] * container.num_threads[2]
           << "u + gidx;\n";
    } else if (res.stage == ShaderStage::Vertex) {
        os << "    v0 = " << (has_sv_vertex_id ? "0u" : "input._auto_vid") << ";\n";
        os << "    v3 = " << (has_sv_instance_id ? "0u" : "input._auto_iid") << ";\n";
        const bool has_swappc = !ssa.blocks.empty() && !ssa.blocks[0].insts.empty() &&
                                ssa.blocks[0].insts[0].isa &&
                                ssa.blocks[0].insts[0].isa->mnemonic == "s_swappc_b64";
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            const std::string up = UpperAscii(ResolveSemantic(inputs[i], true, res.stage));
            if (up == "SV_VERTEXID") { os << "    v0 = uint(input.in" << i << ");\n"; continue; }
            if (up == "SV_INSTANCEID") { os << "    v3 = uint(input.in" << i << ");\n"; continue; }
            const int ch = MaskChannelCount(inputs[i].mask);
            // Scarlett Fetch Shader (s_swappc_b64) legt Vertex-Attribute ab v[4 + register_index * 4] ab;
            // synthetische Roh-Shader ohne s_swappc_b64 starten bei v[register_index * 4].
            const std::uint32_t vbase = (has_swappc ? 4u : 0u) + inputs[i].register_index * 4u;
            for (int c = 0; c < 4 && (vbase + static_cast<std::uint32_t>(c)) < ctx.max_v; ++c) {
                if ((inputs[i].mask & (1u << c)) == 0u) continue;
                const int local_c = PopCountMaskBefore(inputs[i].mask, c);
                if (local_c >= ch) continue;
                const std::string comp = (ch == 1) ? ("input.in" + std::to_string(i))
                                                   : ("input.in" + std::to_string(i) + "." + kCompChar[local_c]);
                if (inputs[i].component_type == 1u) {
                    os << "    v" << (vbase + static_cast<std::uint32_t>(c)) << " = uint(" << comp << ");\n";
                } else if (inputs[i].component_type == 2u) {
                    os << "    v" << (vbase + static_cast<std::uint32_t>(c)) << " = asuint(int(" << comp << "));\n";
                } else {
                    os << "    v" << (vbase + static_cast<std::uint32_t>(c)) << " = asuint(float(" << comp << "));\n";
                }
            }
        }
    } else if (res.stage == ShaderStage::Pixel) {
        const std::string pos_src =
            (ps_sv_pos_idx >= 0) ? ("input.in" + std::to_string(ps_sv_pos_idx)) : "input._auto_svpos";
        if (ssa.uses_half_interp) {
            for (unsigned mode = 0; mode < 2; ++mode) {
                const auto& regs = spi_ps.bary_vgpr[mode];
                const std::string bary = "input._bary" + std::to_string(mode);
                for (unsigned place = 0; place < 3; ++place) {
                    if (regs[place] < 0) continue;
                    std::string location = bary;
                    if (place == 0 && (regs[1] >= 0 || regs[2] >= 0))
                        location = "EvaluateAttributeAtSample(" + bary + ", input._bary_sample)";
                    if (place == 2 && (regs[0] >= 0 || regs[1] >= 0))
                        location = "EvaluateAttributeCentroid(" + bary + ")";
                    os << "    v" << regs[place] << " = asuint(" << location << ".y);\n";
                    os << "    v" << regs[place] + 1 << " = asuint(" << location << ".z);\n";
                }
            }
        }
        for (int c = 0; c < 4; ++c) {
            if (spi_ps.pos_vgpr[c] >= 0 && static_cast<std::uint32_t>(spi_ps.pos_vgpr[c]) < ctx.max_v) {
                if (ps_sv_pos_idx >= 0 || ps_needs_auto_pos) {
                    os << "    v" << spi_ps.pos_vgpr[c] << " = asuint(float(" << pos_src << "." << kCompChar[c] << "));\n";
                }
            }
        }
        if (spi_ps.front_face_vgpr >= 0 && static_cast<std::uint32_t>(spi_ps.front_face_vgpr) < ctx.max_v) {
            const std::string ff_src =
                (ps_sv_ff_idx >= 0) ? ("input.in" + std::to_string(ps_sv_ff_idx)) : "input._auto_ff";
            os << "    v" << spi_ps.front_face_vgpr << " = (" << ff_src << ") ? 1u : 0u;\n";
        }
        if (spi_ps.sample_cov_vgpr >= 0 && static_cast<std::uint32_t>(spi_ps.sample_cov_vgpr) < ctx.max_v) {
            const std::string cov_src =
                (ps_sv_cov_idx >= 0) ? ("uint(input.in" + std::to_string(ps_sv_cov_idx) + ")") : "input._auto_cov";
            os << "    v" << spi_ps.sample_cov_vgpr << " = " << cov_src << ";\n";
        }
        // Nur synthetische Nicht-FSSM-PS ohne VINTRP lesen Attribute direkt aus v[reg*4 + c]
        if (!container.root_abi.has_fssm_abi && !ssa.uses_vintrp) {
            for (std::size_t i = 0; i < inputs.size(); ++i) {
                const std::string up = UpperAscii(ResolveSemantic(inputs[i], true, res.stage));
                if (up == "SV_POSITION" || up == "SV_ISFRONTFACE" || up == "SV_COVERAGE") continue;
                const int ch = MaskChannelCount(inputs[i].mask);
                const std::uint32_t vbase = inputs[i].register_index * 4u;
                for (int c = 0; c < 4 && (vbase + static_cast<std::uint32_t>(c)) < ctx.max_v; ++c) {
                    if ((inputs[i].mask & (1u << c)) == 0u) continue;
                    const int local_c = PopCountMaskBefore(inputs[i].mask, c);
                    if (local_c >= ch) continue;
                    const std::string comp = (ch == 1) ? ("input.in" + std::to_string(i))
                                                       : ("input.in" + std::to_string(i) + "." + kCompChar[local_c]);
                    if (inputs[i].component_type == 1u) {
                        os << "    v" << (vbase + static_cast<std::uint32_t>(c)) << " = uint(" << comp << ");\n";
                    } else if (inputs[i].component_type == 2u) {
                        os << "    v" << (vbase + static_cast<std::uint32_t>(c)) << " = asuint(int(" << comp << "));\n";
                    } else {
                        os << "    v" << (vbase + static_cast<std::uint32_t>(c)) << " = asuint(float(" << comp << "));\n";
                    }
                }
            }
        }
    }

    // Vorwaerts-Datenfluss fuer SGPR-Provenance ueber den gesamten CFG
    SgprProvenance init_prov{};
    init_prov.has_raw_sources = max_sm_minor >= 6 && std::any_of(container.root_abi.table_bindings.begin(),
        container.root_abi.table_bindings.end(), [](const auto& b) { return IsRawUavBinding(b) || IsImageUavBinding(b); });
    for (const auto& tb : container.root_abi.table_bindings) {
        if (tb.table_ptr_sgpr < 128u) {
            init_prov.raw_sources[tb.table_ptr_sgpr] = static_cast<std::uint8_t>(tb.table_ptr_sgpr + 1);
            init_prov.table_base_sgpr[tb.table_ptr_sgpr] = static_cast<int>(tb.table_ptr_sgpr);
            init_prov.heap_base_kind[tb.table_ptr_sgpr] = HeapPtrKind::ResHeap32B;
        }
    }
    for (const auto& rt : container.root_abi.root_tables) {
        if (rt.table_ptr_sgpr < 128u) {
            init_prov.raw_sources[rt.table_ptr_sgpr] = rt.is_sampler_table ? 0 : static_cast<std::uint8_t>(rt.table_ptr_sgpr + 1);
            init_prov.table_base_sgpr[rt.table_ptr_sgpr] = static_cast<int>(rt.table_ptr_sgpr);
            init_prov.heap_base_kind[rt.table_ptr_sgpr] =
                rt.is_sampler_table ? HeapPtrKind::SampHeap16B : HeapPtrKind::ResHeap32B;
        }
    }
    if (container.root_abi.bindless_res_heap_sgpr >= 0 && container.root_abi.bindless_res_heap_sgpr < 128) {
        init_prov.heap_base_kind[static_cast<std::size_t>(container.root_abi.bindless_res_heap_sgpr)] =
            HeapPtrKind::ResHeap32B;
    }
    if (container.root_abi.bindless_samp_heap_sgpr >= 0 && container.root_abi.bindless_samp_heap_sgpr < 128) {
        init_prov.heap_base_kind[static_cast<std::size_t>(container.root_abi.bindless_samp_heap_sgpr)] =
            HeapPtrKind::SampHeap16B;
    }
    if (ctx.has_spilled_user_data) {
        init_prov.is_spilled_ptr[0] = true;
        init_prov.is_spilled_ptr[1] = true;
    }
    for (const auto& rd : container.root_abi.root_descriptors) {
        if (rd.start_sgpr < 128u) {
            const std::uint32_t rc = (rd.kind == ScarlettRootDescKind::RootSrv)
                                         ? 0x100u
                                         : ((rd.kind == ScarlettRootDescKind::RootCbv) ? 0x002u : 0x303u);
            init_prov.loaded_rsrc_idx[rd.start_sgpr] =
                FindDeclResource(decl_resources, rc, rd.register_space, rd.shader_register);
        }
    }

    std::vector<SgprProvenance> entry_provs(ssa.blocks.size());
    std::vector<SgprProvenance> exit_provs(ssa.blocks.size());
    if (!ssa.blocks.empty()) {
        entry_provs[0] = init_prov;
        bool p_changed = true;
        const int max_prov_iters = (std::max)(32, static_cast<int>(ssa.blocks.size()) + 4);
        for (int iter = 0; iter < max_prov_iters && p_changed; ++iter) {
            p_changed = false;
            for (const std::int32_t b_id : ssa.topo_order) {
                const auto b_idx = static_cast<std::size_t>(b_id);
                SgprProvenance in_p = (b_id == 0) ? init_prov : SgprProvenance{};
                for (const std::int32_t pr : ssa.blocks[b_idx].preds) {
                    in_p.MergeFrom(exit_provs[static_cast<std::size_t>(pr)]);
                }
                if (entry_provs[b_idx].MergeFrom(in_p)) p_changed = true;
                SgprProvenance cur_p = entry_provs[b_idx];
                for (const auto& si : ssa.blocks[b_idx].insts) {
                    if (si.isa) StepProvenanceForInst(*si.isa, container, decl_resources, cur_p);
                }
                if (exit_provs[b_idx].MergeFrom(cur_p)) p_changed = true;
            }
        }
        if (p_changed)
            for (auto& entry : entry_provs) entry.has_raw_sources = false;
    }

    DropTracker drop_tracker{};
    if (lds_exceeds_host) drop_tracker.Fail("<lds-capacity>", "guest LDS does not fit into the 32 KiB host groupshared memory");
    // PKT-33 (RA P1-10): an irreducible control-flow graph is not structured (SsaProgram), and its body came out
    // empty while the translation reported success. It is a refusal with a report until it is made reducible.
    if (!ssa.unresolved_branch_pcs.empty()) {
        char why[96]{};
        std::snprintf(why, sizeof(why), "branch at program dword %u has no target instruction (%zu such branches)",
                      ssa.unresolved_branch_pcs.front(), ssa.unresolved_branch_pcs.size());
        drop_tracker.Fail("<unresolved-branch>", why);
    }
    if (ssa.has_irreducible_cfg) drop_tracker.Fail("<irreducible-cfg>", "irreducible control flow is not structured");
    if (ssa.blocks.empty() || container.kind == ContainerKind::OpaqueSignatureOnly) {
        res.used_signature_fallback = true;
        if (res.stage == ShaderStage::Compute && ctx.has_uav_u0) {
            os << "    if (dtid.x == 0xFFFFFFFFu) g_uav0.Store(0u, 0u);\n";
        }
    } else {
        if (ssa.uses_target_var) {
            os << "    int _tgt = 0;\n";
        }
        // PKT-33 (RA N-01, N-03): set where the guest wave ends (s_endpgm) but the host lane has to stay in the program
        // (barrier compute, quad-WQM pixel): loops test it at the head of each iteration and end, as the hardware wave
        // ends. Before, such a lane only had EXEC cleared and every loop it was in ran on to a 65,536-iteration bound.
        if (!ctx.is_multi_vw64_sync) os << "    bool _xsx_ret = false;\n";

        const std::string ret_stmt = (res.stage != ShaderStage::Compute && !outputs.empty()) ? "return output;" : "return;";
        bool lds_dirty = false;
        std::uint32_t wqm_uid = 0u;

        // Prueft rekursiv, ob ein Teilbaum im PS implizite Derivat-MIMG-Operationen (image_sample / _b / _c / get_lod) enthaelt
        std::function<bool(const std::vector<StructuredStmt>&)> stmts_need_ps_quad_deriv =
            [&](const std::vector<StructuredStmt>& list) -> bool {
                if (res.stage != ShaderStage::Pixel) return false;
                for (const auto& s : list) {
                    if (s.kind == StructuredStmtKind::ExecBlock) {
                        const auto& blk = ssa.blocks[static_cast<std::size_t>(s.block_id)];
                        for (const auto& si : blk.insts) {
                            if (!si.isa || si.isa->encoding != InstEncoding::Mimg) continue;
                            const std::string& mn = si.isa->mnemonic;
                            if (mn == "image_get_lod") return true;
                            if (mn.find("image_sample") == 0 &&
                                mn.find("_lz") == std::string::npos &&
                                mn.find("_l") == std::string::npos &&
                                mn.find("_d") == std::string::npos &&
                                mn.find("_cd") == std::string::npos) {
                                return true;
                            }
                        }
                    } else if (stmts_need_ps_quad_deriv(s.then_body) || stmts_need_ps_quad_deriv(s.else_body)) {
                        return true;
                    }
                }
                return false;
            };

        if (res.stage == ShaderStage::Pixel && stmts_need_ps_quad_deriv(ssa.structured_ast)) {
            // Sobald Quad-WQM-Zweige inaktive Helper-Lanes per exec_lo=0 maskieren koennen, muss EXEC geprueft werden
            ctx.exec_is_const_all = false;
        }

        auto inst_may_emit_wg_barrier = [&](const Rdna2Instruction& ins) noexcept -> bool {
            if (ins.encoding == InstEncoding::Sopp && ins.opcode == 10u) return true;
            if (ctx.inject_lds_raw_barriers && ins.encoding == InstEncoding::Ds &&
                ins.mnemonic != "ds_swizzle_b32" && ins.mnemonic.find("read") != std::string::npos) {
                return true;
            }
            if (ctx.is_class_c) {
                if (ins.encoding == InstEncoding::Vopc) return true;
                if (ins.encoding == InstEncoding::Vop3 && ins.opcode < 256u) return true;
                if (ins.mnemonic == "v_add_co_ci_u32" || ins.mnemonic == "v_sub_co_ci_u32" ||
                    ins.mnemonic == "v_subrev_co_ci_u32" || ins.mnemonic == "v_add_co_u32" ||
                    ins.mnemonic == "v_sub_co_u32" || ins.mnemonic == "v_subrev_co_u32" ||
                    ins.mnemonic == "v_mad_u64_u32") {
                    return true;
                }
                if (ins.mnemonic == "v_readfirstlane_b32" || ins.mnemonic == "v_readlane_b32" ||
                    ins.mnemonic == "ds_bpermute_b32" || ins.mnemonic == "ds_append" || ins.mnemonic == "ds_consume") {
                    return true;
                }
            }
            return false;
        };

        std::function<bool(const std::vector<StructuredStmt>&)> stmts_have_wg_barrier =
            [&](const std::vector<StructuredStmt>& list) -> bool {
                for (const auto& s : list) {
                    if (s.kind == StructuredStmtKind::ExecBlock) {
                        const auto& blk = ssa.blocks[static_cast<std::size_t>(s.block_id)];
                        for (const auto& si : blk.insts) {
                            if (si.isa && inst_may_emit_wg_barrier(*si.isa)) return true;
                        }
                    } else if (stmts_have_wg_barrier(s.then_body) || stmts_have_wg_barrier(s.else_body)) {
                        return true;
                    }
                }
                return false;
            };

        auto w64_restore_expr = [](int cur_unif_loop) -> std::string {
            if (cur_unif_loop >= 0) {
                const std::string ls = std::to_string(cur_unif_loop);
                return "!_w64_ret && _w64_lrun_" + ls + " && !_w64_lcont_" + ls;
            }
            return "!_w64_ret";
        };

        std::function<bool(const std::vector<StructuredStmt>&, bool)> stmts_have_loop_exit =
            [&](const std::vector<StructuredStmt>& list, bool return_exits_loop) -> bool {
                for (const auto& s : list) {
                    if (s.kind == StructuredStmtKind::LoopBreak) return true;
                    if (s.kind == StructuredStmtKind::ReturnShader && return_exits_loop) return true;
                    if (s.kind == StructuredStmtKind::IfCond || s.kind == StructuredStmtKind::IfTargetEq) {
                        if (stmts_have_loop_exit(s.then_body, return_exits_loop) ||
                            stmts_have_loop_exit(s.else_body, return_exits_loop)) {
                            return true;
                        }
                    }
                    // Do not recurse into nested NaturalLoop: its LoopBreak breaks the inner loop only.
                }
                return false;
            };

        std::function<void(const std::vector<StructuredStmt>&, int, bool, bool, int, bool)> emit_stmts =
            [&](const std::vector<StructuredStmt>& list, int indent, bool inside_varying,
                bool inside_quad_wqm, int cur_unif_loop, bool in_plain_loop) {
                const std::string pad(static_cast<std::size_t>(indent * 4), ' ');
                for (const auto& st : list) {
                    switch (st.kind) {
                        case StructuredStmtKind::ExecBlock: {
                            const auto& blk = ssa.blocks[static_cast<std::size_t>(st.block_id)];
                            SgprProvenance cur_prov = entry_provs[static_cast<std::size_t>(st.block_id)];
                            // PKT-42 (DEC-222): consecutive instructions that only write VGPRs for active lanes share
                            // one `if (exec)` instead of one ternary per instruction. The monster compute shader
                            // d48abe6c..._cs carried 11,857 such ternaries (58 % of its HLSL). Runs of 2 or more only;
                            // everything that is not a pure predicated VGPR write ends the run unchanged.
                            const bool may_group = !ctx.exec_is_const_all && !ctx.is_class_c && !ctx.is_multi_vw64_sync;
                            const std::string group_cond = EmitLaneActiveExpr(ctx);
                            std::vector<std::pair<std::string, std::string>> run;  // original line, ungated line
                            const auto flush_run = [&] {
                                if (run.size() >= 2u) {
                                    os << pad << "if (" << group_cond << ") {\n";
                                    for (const auto& r : run) os << pad << "    " << r.second << "\n";
                                    os << pad << "}\n";
                                } else {
                                    for (const auto& r : run) os << pad << r.first << "\n";
                                }
                                run.clear();
                            };
                            // AUD-42 A42-07: SCC live after each instruction of this block (backward from the block's
                            // live-out and its own SCC branch).
                            std::vector<std::uint8_t> scc_after(blk.insts.size(), 1u);
                            if (ctx.scc_live_out && static_cast<std::size_t>(st.block_id) < ctx.scc_live_out->size()) {
                                bool live = (*ctx.scc_live_out)[static_cast<std::size_t>(st.block_id)] != 0u ||
                                            blk.branch_cond == BranchCondKind::SccZero ||
                                            blk.branch_cond == BranchCondKind::SccNonZero;
                                for (std::size_t j = blk.insts.size(); j-- > 0u;) {
                                    scc_after[j] = live ? 1u : 0u;
                                    const auto* isa = blk.insts[j].isa;
                                    if (!isa) continue;
                                    if (InstWritesScc(*isa)) live = false;
                                    if (InstReadsScc(*isa)) live = true;
                                }
                            }
                            std::size_t inst_idx = 0u;
                            for (const auto& si : blk.insts) {
                                ctx.scc_live = scc_after[inst_idx++] != 0u;
                                if (!si.isa) continue;
                                drop_tracker.BeginInst();
                                // PKT-33 (RA S-08): a buffer, image or flat access with LDS, TFE or LWE semantics
                                // (data into LDS, an extra residency status register, LOD warning) has no
                                // translation; it is refused with a report instead of running as a plain access.
                                if (si.isa->mem_lds || si.isa->mem_tfe || si.isa->mem_lwe) {
                                    drop_tracker.Drop(*si.isa, si.isa->mem_lds ? "LDS-destination memory access is not translated"
                                                               : "TFE/LWE residency status is not translated");
                                }
                                std::ostringstream line_os;
                                (void)EmitInstructionHlsl(line_os, ctx, *si.isa, cur_prov, lds_dirty, drop_tracker, inside_varying);
                                const std::string ls = line_os.str();
                                const bool syncs = HlslTextHasGroupSync(ls);
                                if (syncs && !inst_may_emit_wg_barrier(*si.isa)) {
                                    // The enclosing branches were laid out without this rendezvous.
                                    drop_tracker.Drop(*si.isa, "workgroup synchronization outside the uniform control-flow analysis");
                                }
                                if (may_group && !syncs && !ls.empty()) {
                                    std::vector<std::pair<std::string, std::string>> lines;
                                    bool all = true;
                                    std::size_t start = 0u;
                                    while (all && start < ls.size()) {
                                        std::size_t nl = ls.find('\n', start);
                                        if (nl == std::string::npos) nl = ls.size();
                                        std::string line = ls.substr(start, nl - start);
                                        start = nl + 1u;
                                        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                                        if (line.empty()) continue;
                                        std::string ungated;
                                        all = UngatePredicatedVgprLine(line, group_cond, ungated);
                                        if (all) lines.emplace_back(std::move(line), std::move(ungated));
                                    }
                                    if (all && !lines.empty()) {
                                        for (auto& l : lines) run.push_back(std::move(l));
                                        continue;
                                    }
                                }
                                flush_run();
                                if (!ls.empty()) {
                                    if (ctx.is_multi_vw64_sync && !syncs) {
                                        os << pad << "if (_w64_act) {\n";
                                        std::size_t start = 0u;
                                        while (start < ls.size()) {
                                            const std::size_t nl = ls.find('\n', start);
                                            if (nl == std::string::npos) {
                                                os << pad << "    " << ls.substr(start) << "\n";
                                                break;
                                            }
                                            os << pad << "    " << ls.substr(start, nl - start + 1u);
                                            start = nl + 1u;
                                        }
                                        os << pad << "}\n";
                                    } else {
                                        os << pad << ls;
                                    }
                                }
                            }
                            flush_run();
                            ctx.scc_live = true; // A42-07: liveness holds only inside this block
                            break;
                        }
                        case StructuredStmtKind::SetTarget: {
                            if (ctx.is_multi_vw64_sync) {
                                os << pad << "if (_w64_act) { _tgt = " << st.target_pos << "; }\n";
                            } else {
                                os << pad << "_tgt = " << st.target_pos << ";\n";
                            }
                            break;
                        }
                        case StructuredStmtKind::ReturnShader: {
                            if (ctx.is_multi_vw64_sync) {
                                os << pad << "if (_w64_act) { _w64_ret = true; _w64_act = false; exec_lo = 0u; exec_hi = 0u;";
                                if (cur_unif_loop >= 0) {
                                    os << " _w64_lrun_" << cur_unif_loop << " = false;";
                                }
                                if (ssa.uses_target_var) {
                                    os << " _tgt = " << static_cast<int>(ssa.topo_order.size()) << ";";
                                }
                                os << " }\n";
                                if (in_plain_loop) {
                                    os << pad << "if (!_w64_act) break;\n";
                                }
                            } else if ((ctx.has_any_barrier && inside_varying) || inside_quad_wqm) {
                                // In Barrier-CS oder Quad-WQM-PS darf keine einzelne Lane das Quad/Workgroup verlassen:
                                // stattdessen EXEC loeschen und falls _tgt aktiv, ans Ende setzen!
                                os << pad << "exec_lo = 0u; exec_hi = 0u; _xsx_ret = true;";
                                if (ssa.uses_target_var) {
                                    os << " _tgt = " << static_cast<int>(ssa.topo_order.size()) << ";";
                                }
                                os << "\n";
                            } else {
                                os << pad << ret_stmt << "\n";
                            }
                            break;
                        }
                        case StructuredStmtKind::LoopBreak: {
                            if (ctx.is_multi_vw64_sync && !in_plain_loop && cur_unif_loop >= 0) {
                                os << pad << "if (_w64_act) { _w64_lrun_" << cur_unif_loop << " = false; _w64_act = false; }\n";
                            } else {
                                os << pad << "break;\n";
                            }
                            break;
                        }
                        case StructuredStmtKind::LoopContinue: {
                            if (ctx.is_multi_vw64_sync && !in_plain_loop && cur_unif_loop >= 0) {
                                os << pad << "if (_w64_act) { _w64_lcont_" << cur_unif_loop << " = true; _w64_act = false; }\n";
                            } else {
                                os << pad << "continue;\n";
                            }
                            break;
                        }
                        case StructuredStmtKind::IfCond: {
                            const bool cond_varies = (st.cond == BranchCondKind::ExecZero ||
                                                      st.cond == BranchCondKind::ExecNonZero ||
                                                      st.cond == BranchCondKind::VccZero ||
                                                      st.cond == BranchCondKind::VccNonZero);
                            const std::string cexpr = FormatBranchCondExpr(ctx, st.cond);
                            if (ctx.is_multi_vw64_sync) {
                                if (stmts_have_wg_barrier(st.then_body) || stmts_have_wg_barrier(st.else_body)) {
                                    const std::uint32_t wid = ++wqm_uid;
                                    os << pad << "{\n"
                                       << pad << "    bool _wprev_" << wid << " = _w64_act;\n"
                                       << pad << "    bool _wc_" << wid << " = _wprev_" << wid << " && (" << cexpr << ");\n"
                                       << pad << "    bool _we_" << wid << " = "
                                       << (st.else_body.empty() ? "false" : ("_wprev_" + std::to_string(wid) + " && !_wc_" + std::to_string(wid))) << ";\n"
                                       << pad << "    uint2 _wv_" << wid << " = W64_GroupVote(_w64, _wc_" << wid << ", _we_" << wid << ");\n"
                                       << pad << "    if (_wv_" << wid << ".x != 0u) {\n"
                                       << pad << "        _w64_act = _wc_" << wid << ";\n";
                                    emit_stmts(st.then_body, indent + 2, true, inside_quad_wqm, cur_unif_loop, false);
                                    os << pad << "    }\n";
                                    if (!st.else_body.empty()) {
                                        os << pad << "    if (_wv_" << wid << ".y != 0u) {\n"
                                           << pad << "        _w64_act = _we_" << wid << ";\n";
                                        emit_stmts(st.else_body, indent + 2, true, inside_quad_wqm, cur_unif_loop, false);
                                        os << pad << "    }\n";
                                    }
                                    os << pad << "    _w64_act = _wprev_" << wid << " && " << w64_restore_expr(cur_unif_loop) << ";\n"
                                       << pad << "}\n";
                                } else {
                                    os << pad << "if (_w64_act && (" << cexpr << ")) {\n";
                                    emit_stmts(st.then_body, indent + 1, inside_varying || cond_varies, inside_quad_wqm, cur_unif_loop, in_plain_loop);
                                    if (!st.else_body.empty()) {
                                        os << pad << "} else if (_w64_act) {\n";
                                        emit_stmts(st.else_body, indent + 1, inside_varying || cond_varies, inside_quad_wqm, cur_unif_loop, in_plain_loop);
                                    }
                                    os << pad << "}\n";
                                }
                            } else if (res.stage == ShaderStage::Pixel && cond_varies &&
                                (stmts_need_ps_quad_deriv(st.then_body) || stmts_need_ps_quad_deriv(st.else_body))) {
                                const std::uint32_t qid = ++wqm_uid;
                                os << pad << "{\n"
                                   << pad << "    bool _lc_" << qid << " = (" << cexpr << ");\n"
                                   << pad << "    bool _qt_" << qid << " = Rdna2_QuadAny(_lc_" << qid << ");\n"
                                   << pad << "    bool _qe_" << qid << " = "
                                   << (st.else_body.empty() ? "false" : ("Rdna2_QuadAny(!_lc_" + std::to_string(qid) + ")")) << ";\n"
                                   << pad << "    uint _qelo_" << qid << " = exec_lo, _qehi_" << qid << " = exec_hi;\n"
                                   << pad << "    if (_qt_" << qid << ") {\n"
                                   << pad << "        if (!_lc_" << qid << ") { exec_lo = 0u; exec_hi = 0u; }\n";
                                emit_stmts(st.then_body, indent + 2, true, true, -1, false);
                                os << pad << "        if (!_lc_" << qid << ") { exec_lo = _qelo_" << qid
                                   << "; exec_hi = _qehi_" << qid << "; } else { _qelo_" << qid
                                   << " = exec_lo; _qehi_" << qid << " = exec_hi; }\n"
                                   << pad << "    }\n";
                                if (!st.else_body.empty()) {
                                    os << pad << "    if (_qe_" << qid << ") {\n"
                                       << pad << "        if (_lc_" << qid << ") { exec_lo = 0u; exec_hi = 0u; }\n";
                                    emit_stmts(st.else_body, indent + 2, true, true, -1, false);
                                    os << pad << "        if (_lc_" << qid << ") { exec_lo = _qelo_" << qid
                                       << "; exec_hi = _qehi_" << qid << "; }\n"
                                       << pad << "    }\n";
                                }
                                os << pad << "}\n";
                            } else {
                                // PKT-33 (RA P1-11): in a program with a workgroup barrier whose host wave is the guest
                                // wave, s_cbranch_execz/vccz is taken when no lane of the wave has the bit and
                                // execnz/vccnz when any has it, and the body runs with the lanes' EXEC as on the
                                // hardware. Before, each lane decided by its own mask and skipped barriers the wave
                                // executes.
                                std::string uexpr = cexpr;
                                const bool zero = st.cond == BranchCondKind::ExecZero || st.cond == BranchCondKind::VccZero;
                                if (cond_varies && ctx.wave_uniform_branches) {
                                    uexpr = zero ? "!Rdna2_GuestWaveAny(!(" + cexpr + "))" : "Rdna2_GuestWaveAny(" + cexpr + ")";
                                } else if (cond_varies && std::find(ctx.group_vote_ifs.begin(), ctx.group_vote_ifs.end(), &st) !=
                                                              ctx.group_vote_ifs.end()) {
                                    // Split wave64 program: the group decides (the hardware waves agree here, or the
                                    // barrier in the branch or loop would not be reached by all of them).
                                    uexpr = zero ? "!Rdna2_GroupAny(!(" + cexpr + "))" : "Rdna2_GroupAny(" + cexpr + ")";
                                }
                                os << pad << "if (" << uexpr << ") {\n";
                                emit_stmts(st.then_body, indent + 1, inside_varying || cond_varies, inside_quad_wqm, -1, false);
                                if (!st.else_body.empty()) {
                                    os << pad << "} else {\n";
                                    emit_stmts(st.else_body, indent + 1, inside_varying || cond_varies, inside_quad_wqm, -1, false);
                                }
                                os << pad << "}\n";
                            }
                            break;
                        }
                        case StructuredStmtKind::IfTargetEq: {
                            if (ctx.is_multi_vw64_sync) {
                                if (stmts_have_wg_barrier(st.then_body)) {
                                    const std::uint32_t wid = ++wqm_uid;
                                    os << pad << "{\n"
                                       << pad << "    bool _wprev_" << wid << " = _w64_act;\n"
                                       << pad << "    bool _wt_" << wid << " = _wprev_" << wid << " && (_tgt == " << st.target_pos << ");\n"
                                       << pad << "    if (W64_GroupVote(_w64, _wt_" << wid << ", false).x != 0u) {\n"
                                       << pad << "        _w64_act = _wt_" << wid << ";\n";
                                    emit_stmts(st.then_body, indent + 2, inside_varying, inside_quad_wqm, cur_unif_loop, false);
                                    os << pad << "    }\n"
                                       << pad << "    _w64_act = _wprev_" << wid << " && " << w64_restore_expr(cur_unif_loop) << ";\n"
                                       << pad << "}\n";
                                } else {
                                    os << pad << "if (_w64_act && (_tgt == " << st.target_pos << ")) {\n";
                                    emit_stmts(st.then_body, indent + 1, inside_varying, inside_quad_wqm, cur_unif_loop, in_plain_loop);
                                    os << pad << "}\n";
                                }
                            } else {
                                os << pad << "if (_tgt == " << st.target_pos << ") {\n";
                                emit_stmts(st.then_body, indent + 1, inside_varying, inside_quad_wqm, -1, false);
                                os << pad << "}\n";
                            }
                            break;
                        }
                        case StructuredStmtKind::NaturalLoop: {
                            // PKT-33 (RA N-01): every loop counts its iterations under the reporting safety net
                            // (shader/net_report.h); the site is the guest program offset of the loop header.
                            const std::uint32_t net_site =
                                (st.block_id >= 0 && static_cast<std::size_t>(st.block_id) < ssa.blocks.size())
                                    ? ssa.blocks[static_cast<std::size_t>(st.block_id)].start_pc
                                    : 0u;
                            const std::string end_tgt =
                                ssa.uses_target_var ? " _tgt = " + std::to_string(ssa.topo_order.size()) + ";" : "";
                            // Head of the iteration: past the cap the loop writes a record, the lane ends, the loop stops.
                            // PKT-45: loops that synchronize the group stop (and report) before the driver's TDR.
                            const std::uint32_t loop_cap =
                                stmts_have_wg_barrier(st.then_body) ? kNetBarrierLoopCap : kNetLoopCap;
                            const auto net_check = [&](const std::string& counter, bool has_exit, const std::string& end_lane) {
                                return "if (" + counter + " >= " + std::to_string(loop_cap) + "u) { Rdna2_NetReport(" +
                                       std::to_string(net_site) + "u, " +
                                       std::to_string(static_cast<std::uint32_t>(has_exit ? NetSiteKind::LoopWithExit
                                                                                            : NetSiteKind::LoopWithoutExit)) +
                                       "u, " + counter + "); " + end_lane + end_tgt + " break; }\n";
                            };
                            if (ctx.is_multi_vw64_sync) {
                                const std::string w64_end_lane =
                                    "_w64_ret = true; _w64_act = false; exec_lo = 0u; exec_hi = 0u;" +
                                    (cur_unif_loop >= 0 ? " _w64_lrun_" + std::to_string(cur_unif_loop) + " = false;"
                                                        : std::string());
                                if (stmts_have_wg_barrier(st.then_body)) {
                                    const int lid = static_cast<int>(++wqm_uid);
                                    // The group votes each iteration, so the counter is the same in every lane.
                                    const std::string cnt = "_xsx_ln_" + std::to_string(lid);
                                    os << pad << "{\n"
                                       << pad << "    bool _wprev_l_" << lid << " = _w64_act;\n"
                                       << pad << "    bool _w64_lrun_" << lid << " = _wprev_l_" << lid << ";\n"
                                       << pad << "    if (W64_GroupVote(_w64, _w64_lrun_" << lid << ", false).x != 0u) {\n"
                                       << pad << "        [loop] for (uint " << cnt << " = 0u;; ++" << cnt << ") {\n"
                                       << pad << "            "
                                       << net_check(cnt, true, "_w64_ret = true; _w64_act = false; exec_lo = 0u; exec_hi = 0u;")
                                       << pad << "            bool _w64_lcont_" << lid << " = false;\n"
                                       << pad << "            _w64_act = _w64_lrun_" << lid << ";\n";
                                    if (ssa.uses_target_var) {
                                        os << pad << "            if (_w64_act) { _tgt = " << st.target_pos << "; }\n";
                                    }
                                    emit_stmts(st.then_body, indent + 3, true, inside_quad_wqm, lid, false);
                                    os << pad << "            if (W64_GroupVote(_w64, _w64_lrun_" << lid << " && !_w64_ret, false).x == 0u) break;\n"
                                       << pad << "        }\n"
                                       << pad << "    }\n"
                                       << pad << "    _w64_act = _wprev_l_" << lid << " && " << w64_restore_expr(cur_unif_loop) << ";\n"
                                       << pad << "}\n";
                                } else {
                                    const bool has_exit = stmts_have_loop_exit(st.then_body, true);
                                    const std::string cnt = "_xsx_ln_" + std::to_string(++wqm_uid);
                                    os << pad << "if (_w64_act) {\n"
                                       << pad << "    [loop] for (uint " << cnt << " = 0u;; ++" << cnt << ") {\n"
                                       << pad << "        " << net_check(cnt, has_exit, w64_end_lane);
                                    if (ssa.uses_target_var) {
                                        os << pad << "        _tgt = " << st.target_pos << ";\n";
                                    }
                                    emit_stmts(st.then_body, indent + 2, true, inside_quad_wqm, cur_unif_loop, true);
                                    os << pad << "    }\n";
                                    if (!has_exit) {
                                        os << pad << "    _w64_ret = true; _w64_act = false; exec_lo = 0u; exec_hi = 0u;";
                                        if (cur_unif_loop >= 0) {
                                            os << " _w64_lrun_" << cur_unif_loop << " = false;";
                                        }
                                        if (ssa.uses_target_var) {
                                            os << " _tgt = " << static_cast<int>(ssa.topo_order.size()) << ";";
                                        }
                                        os << "\n";
                                    }
                                    if (in_plain_loop) {
                                        os << pad << "    if (!_w64_act) break;\n";
                                    }
                                    os << pad << "}\n";
                                }
                            } else {
                                // In barrier compute and quad-WQM pixel code s_endpgm does not leave the program
                                // (ReturnShader sets _xsx_ret); the loop ends where the hardware wave would end.
                                const bool return_exits = !ctx.has_any_barrier && !inside_quad_wqm;
                                const bool has_exit = stmts_have_loop_exit(st.then_body, return_exits);
                                const std::uint32_t ln = ++wqm_uid;
                                const std::string cnt = "_xsx_ln_" + std::to_string(ln);
                                // A loop whose body synchronizes the group and that only ends where the guest waves
                                // end: the group ends it together once no lane is left (one vote per iteration, two
                                // alternating words so that a vote is never cleared while it is read).
                                const bool group_vote = !return_exits && !has_exit && stmts_have_wg_barrier(st.then_body);
                                const std::string lv = "_xsx_lv_" + std::to_string(ln);
                                if (group_vote) {
                                    runtime_helpers << "groupshared uint " << lv << "[2];\n";
                                    os << pad << lv << "[0] = 0u; " << lv << "[1] = 0u;\n"
                                       << pad << "GroupMemoryBarrierWithGroupSync();\n";
                                }
                                os << pad << "[loop] for (uint " << cnt << " = 0u;; ++" << cnt << ") {\n"
                                   << pad << "    " << net_check(cnt, has_exit, "exec_lo = 0u; exec_hi = 0u; _xsx_ret = true;");
                                if (group_vote) {
                                    os << pad << "    if (!_xsx_ret) InterlockedOr(" << lv << "[" << cnt << " & 1u], 1u);\n"
                                       << pad << "    GroupMemoryBarrierWithGroupSync();\n"
                                       << pad << "    uint _xsx_la_" << ln << " = " << lv << "[" << cnt << " & 1u]; " << lv << "[(" << cnt
                                       << " + 1u) & 1u] = 0u;\n"
                                       << pad << "    GroupMemoryBarrierWithGroupSync();\n"
                                       << pad << "    if (_xsx_la_" << ln << " == 0u) break;\n";
                                } else if (!return_exits && !stmts_have_wg_barrier(st.then_body)) {
                                    os << pad << "    if (_xsx_ret) break;\n";
                                }
                                if (ssa.uses_target_var) {
                                    os << pad << "    _tgt = " << st.target_pos << ";\n";
                                }
                                emit_stmts(st.then_body, indent + 1, true, inside_quad_wqm, -1, false);
                                os << pad << "}\n";
                                if (!has_exit) {
                                    os << pad << "exec_lo = 0u; exec_hi = 0u;";
                                    if (ssa.uses_target_var) {
                                        os << " _tgt = " << static_cast<int>(ssa.topo_order.size()) << ";";
                                    }
                                    os << "\n";
                                }
                            }
                            break;
                        }
                    }
                }
            };

        // PKT-33 (RA P1-11): programs with a workgroup barrier whose host wave is the guest wave decide EXEC/VCC
        // branches for the guest wave (emit_stmts, IfCond). A split wave64 program (each wave32 half on its own mask)
        // needs the wave64 bridge; compute and, since PKT-33, mesh programs without it are refused below.
        const std::uint32_t group_threads = w64.orig_threads[0] * w64.orig_threads[1] * w64.orig_threads[2];
        const bool barrier_program = stmts_have_wg_barrier(ssa.structured_ast);
        // AUD-42 A42-04 (Hydrogen review): not only with a barrier. On the guest every branch moves the whole wave;
        // a lane that left a per-lane branch was missing as the source of cross-lane reads (ds_swizzle, DPP,
        // v_readlane: 0 on NVIDIA), wave counts (s_bcnt1 exec, ds_append) counted too few lanes and SALU results
        // (SGPRs, SCC) diverged between lanes. The body runs with the lanes' EXEC as on the hardware.
        ctx.wave_uniform_branches = !ctx.is_class_c && (res.stage == ShaderStage::Compute || mesh) &&
                                    (ctx.is_wave32 || group_threads <= 32u);
        // AUD-42 A42-05: masks copied into SGPRs are compared and counted as the guest's bit mask too.
        const std::vector<std::uint8_t> lane_mask_ops =
            ctx.wave_uniform_branches ? LaneMaskOperandsByPc(ssa) : std::vector<std::uint8_t>{};
        ctx.lane_mask_ops = &lane_mask_ops;
        // AUD-42 A42-07 (Hydrogen review 3, Q4): backward SCC liveness per block (per block id, so blocks duplicated by
        // node splitting keep their own successors). Only used where SCC needs a ballot (wave-uniform programs).
        std::vector<std::uint8_t> scc_live_out;
        if (ctx.wave_uniform_branches && !ssa.blocks.empty()) {
            const std::size_t nb = ssa.blocks.size();
            std::vector<std::uint8_t> use(nb, 0u), kill(nb, 0u), live_in(nb, 0u);
            scc_live_out.assign(nb, 0u);
            for (std::size_t b = 0u; b < nb; ++b) {
                const auto& blk = ssa.blocks[b];
                bool killed = false;
                for (const auto& si : blk.insts) {
                    if (!si.isa) continue;
                    if (!killed && InstReadsScc(*si.isa)) use[b] = 1u;
                    if (InstWritesScc(*si.isa)) killed = true;
                }
                if (!killed && (blk.branch_cond == BranchCondKind::SccZero || blk.branch_cond == BranchCondKind::SccNonZero))
                    use[b] = 1u;
                kill[b] = killed ? 1u : 0u;
            }
            for (bool changed = true; changed;) {
                changed = false;
                for (std::size_t b = nb; b-- > 0u;) {
                    std::uint8_t lo = 0u;
                    for (const std::int32_t s : ssa.blocks[b].succs) {
                        if (s >= 0 && static_cast<std::size_t>(s) < nb) lo |= live_in[static_cast<std::size_t>(s)];
                    }
                    const std::uint8_t li = static_cast<std::uint8_t>(use[b] | (kill[b] ? 0u : lo));
                    if (lo != scc_live_out[b] || li != live_in[b]) {
                        scc_live_out[b] = lo;
                        live_in[b] = li;
                        changed = true;
                    }
                }
            }
            ctx.scc_live_out = &scc_live_out;
        }
        if (!ctx.is_class_c && !ctx.is_wave32 && (res.stage == ShaderStage::Compute || mesh) &&
            group_threads > 32u && barrier_program) {
            // Each wave32 half would evaluate EXEC/VCC branches on its own mask. The group decides every branch that
            // encloses a workgroup barrier, and every branch that leaves or continues a loop holding one. Before,
            // compute programs of this form were refused and mesh programs ran with divergent barriers.
            const auto varies = [](BranchCondKind c) {
                return c == BranchCondKind::ExecZero || c == BranchCondKind::ExecNonZero || c == BranchCondKind::VccZero ||
                       c == BranchCondKind::VccNonZero;
            };
            std::function<bool(const std::vector<StructuredStmt>&)> has_loop_transfer =
                [&](const std::vector<StructuredStmt>& list) -> bool {
                    for (const auto& s : list) {
                        if (s.kind == StructuredStmtKind::LoopBreak || s.kind == StructuredStmtKind::LoopContinue) return true;
                        if (s.kind == StructuredStmtKind::NaturalLoop) continue; // its transfers stay inside it
                        if (has_loop_transfer(s.then_body) || has_loop_transfer(s.else_body)) return true;
                    }
                    return false;
                };
            // A branch that sets the jump target (_tgt) decides later _tgt branches, which may hold a barrier; it is
            // decided by the group too, except inside a loop without a barrier (lanes reach it unequally often).
            std::function<bool(const std::vector<StructuredStmt>&)> has_set_target =
                [&](const std::vector<StructuredStmt>& list) -> bool {
                    for (const auto& s : list) {
                        if (s.kind == StructuredStmtKind::SetTarget) return true;
                        if (has_set_target(s.then_body) || has_set_target(s.else_body)) return true;
                    }
                    return false;
                };
            std::function<void(const std::vector<StructuredStmt>&, bool, bool)> mark =
                [&](const std::vector<StructuredStmt>& list, bool in_barrier_loop, bool in_plain_loop) {
                    for (const auto& s : list) {
                        if (s.kind == StructuredStmtKind::NaturalLoop) {
                            const bool barrier_loop = stmts_have_wg_barrier(s.then_body);
                            mark(s.then_body, barrier_loop, in_plain_loop || !barrier_loop);
                            continue;
                        }
                        if (s.kind == StructuredStmtKind::IfCond && varies(s.cond) &&
                            (stmts_have_wg_barrier(s.then_body) || stmts_have_wg_barrier(s.else_body) ||
                             (in_barrier_loop && (has_loop_transfer(s.then_body) || has_loop_transfer(s.else_body))) ||
                             (ssa.uses_target_var && !in_plain_loop &&
                              (has_set_target(s.then_body) || has_set_target(s.else_body))))) {
                            ctx.group_vote_ifs.push_back(&s);
                        }
                        mark(s.then_body, in_barrier_loop, in_plain_loop);
                        mark(s.else_body, in_barrier_loop, in_plain_loop);
                    }
                };
            mark(ssa.structured_ast, false, false);
            if (!ctx.group_vote_ifs.empty()) {
                // The vote words start cleared; every thread of the group arrives here.
                os << "    if (gidx < 2u) _xsx_gv[gidx] = 0u;\n    GroupMemoryBarrierWithGroupSync();\n";
            }
        }
        emit_stmts(ssa.structured_ast, 1, false, false, -1, false);
    }

    if (res.stage != ShaderStage::Compute && !outputs.empty()) {
        os << "    return output;\n";
    }
    os << "}\n";

    if (w64.serial_independent_waves && max_sm_minor >= 6u) {
        const auto x = w64.orig_threads[0], y = w64.orig_threads[1], z = w64.orig_threads[2];
        const auto total = x * y * z;
        os << "[WaveSize(32)]\n[numthreads(64, 1, 1)]\nvoid " << res.entry_point
           << "(uint physical : SV_GroupIndex, uint3 gid : SV_GroupID) {\n";
        if (emit_dispatch_meta) {
            os << "    if (_xsx_group_fold_stride != 0u) {\n"
               << "        uint _lin_x = gid.x + (gid.y % _xsx_group_fold_stride) * 32768u;\n"
               << "        gid.y = gid.y / _xsx_group_fold_stride;\n"
               << "        gid.x = _lin_x;\n"
               << "        if (gid.x >= _xsx_group_fold_orig_x) return;\n"
               << "    }\n";
        }
        os // The ordering of hardware lanes within a workgroup is implementation-defined.
           << "    uint lane = (WaveActiveAnyTrue(physical == 0u) ? 0u : 32u) + WaveGetLaneIndex();\n"
           << "    [loop] for (uint base = 0u; base < " << total << "u; base += 64u) {\n"
           << "        uint i = base + lane;\n"
           << "        uint3 local = uint3(i % " << x << "u, (i / " << x << "u) % " << y << "u, i / " << x*y << "u);\n"
           << "        _xsx_compute_wave(gid * uint3(" << x << "u, " << y << "u, " << z << "u) + local, local, gid, i);\n"
           << "        if (base + 64u < " << total << "u) GroupMemoryBarrierWithGroupSync();\n"
           << "    }\n}\n";
    }

    if (mesh) {
        const bool triangle = container.mesh_topology == 2;
        const char* itype = triangle ? "uint3" : "uint2";
        os << "[outputtopology(\"" << (triangle ? "triangle" : "line") << "\")]\n"
           << "[numthreads(" << container.num_threads[0] << "," << container.num_threads[1] << "," << container.num_threads[2] << ")]\n"
           << "void MSMain(uint3 gid : SV_GroupID, uint gidx : SV_GroupIndex, out vertices PSOut verts["
           << container.mesh_max_vertices << "], out indices " << itype << " prims[" << container.mesh_max_primitives << "]) {\n"
           << "    if (gidx == 0u) _xsx_mesh_count = 0u;\n    GroupMemoryBarrierWithGroupSync();\n"
           << "    uint prim; PSOut vertex = _xsx_mesh_body(gid, gidx, prim);\n    GroupMemoryBarrierWithGroupSync();\n"
           << "    uint packed = _xsx_mesh_count; uint nv = min(packed & 0x7ffu, " << container.mesh_max_vertices
           << "u); uint np = min((packed >> 12u) & 0x7ffu, " << container.mesh_max_primitives << "u);\n"
           << "    SetMeshOutputCounts(nv, np);\n    if (gidx < nv) verts[gidx] = vertex;\n"
           // Each 10-bit RDNA2 corner carries a 9-bit vertex index and a rasterization edge flag.
           << "    if (gidx < np) { " << itype << " indices = " << itype << "(prim & 511u, (prim >> 10) & 511u"
           << (triangle ? ", (prim >> 20) & 511u" : "") << ");\n"
           << "        prims[gidx] = ((prim & 0x80000000u) != 0u || any(indices >= nv)) ? (" << itype << ")0 : indices; }\n}\n";
    }

    res.dropped_instructions = drop_tracker.count;
    std::sort(drop_tracker.untracked_address_load_pcs.begin(), drop_tracker.untracked_address_load_pcs.end());
    drop_tracker.untracked_address_load_pcs.erase(
        std::unique(drop_tracker.untracked_address_load_pcs.begin(), drop_tracker.untracked_address_load_pcs.end()),
        drop_tracker.untracked_address_load_pcs.end());
    res.untracked_address_load_pcs = std::move(drop_tracker.untracked_address_load_pcs);
    res.first_drop_reason = std::move(drop_tracker.first_reason);
    res.dropped_mnemonics = std::move(drop_tracker.mnemonics);
    res.source = os.str();
    const std::size_t helper_at = res.source.find(kRuntimeHelperSentinel);
    if (helper_at != std::string::npos) {
        const std::size_t sentinel_len = std::char_traits<char>::length(kRuntimeHelperSentinel);
        res.source.erase(helper_at, sentinel_len);
        res.source.insert(helper_at, KeepReferencedHelpers(runtime_helpers.str(), res.source));
    }
    return res;
}

} // namespace xsx::shader
