#include "shader/scarlett_root_abi.h"
#include "common/dxgi_format.h"
#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>

namespace xsx::shader {

namespace {

std::uint16_t ReadU16(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint32_t ReadU32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint64_t ReadU64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

// PSV resource type of a table binding with a known DXIL resource kind.
std::uint32_t PsvTypeForKind(std::uint32_t rclass, std::uint32_t kind, std::uint32_t fallback) noexcept {
    if (rclass == 0x302u) return static_cast<std::uint32_t>(PsvResourceType::Cbv);
    const bool uav = rclass == 0x303u;
    if (kind == 11u) return static_cast<std::uint32_t>(uav ? PsvResourceType::UavRaw : PsvResourceType::SrvRaw);
    if (kind == 12u) return static_cast<std::uint32_t>(uav ? PsvResourceType::UavStructured : PsvResourceType::SrvStructured);
    if (kind == 10u || (kind >= 1u && kind <= 9u))
        return static_cast<std::uint32_t>(uav ? PsvResourceType::UavTyped : PsvResourceType::SrvTyped);
    return fallback;
}

D3D12_SHADER_COMPONENT_MAPPING MapGfx10DstSel(std::uint32_t sel) noexcept {
    switch (sel & 0x7u) {
        case 0u: return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
        case 1u: return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1;
        case 4u: return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_0;
        case 5u: return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_1;
        case 6u: return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_2;
        case 7u: return D3D12_SHADER_COMPONENT_MAPPING_FROM_MEMORY_COMPONENT_3;
        default: return D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
    }
}

UINT DecodeComponentMapping(std::uint32_t word3) noexcept {
    const auto sx = MapGfx10DstSel((word3 >> 0) & 0x7u);
    const auto sy = MapGfx10DstSel((word3 >> 3) & 0x7u);
    const auto sz = MapGfx10DstSel((word3 >> 6) & 0x7u);
    const auto sw = MapGfx10DstSel((word3 >> 9) & 0x7u);
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(sx, sy, sz, sw);
}

DXGI_FORMAT DecodeGfx10BufFormat(std::uint32_t dfmt, std::uint32_t nfmt) noexcept {
    switch (dfmt & 0xFu) {
        case 1u: // 8
            if (nfmt == 0u) return DXGI_FORMAT_R8_UNORM;
            if (nfmt == 1u) return DXGI_FORMAT_R8_SNORM;
            if (nfmt == 4u) return DXGI_FORMAT_R8_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R8_SINT;
            return DXGI_FORMAT_R8_UNORM;
        case 2u: // 16
            if (nfmt == 0u) return DXGI_FORMAT_R16_UNORM;
            if (nfmt == 1u) return DXGI_FORMAT_R16_SNORM;
            if (nfmt == 4u) return DXGI_FORMAT_R16_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R16_SINT;
            if (nfmt == 7u) return DXGI_FORMAT_R16_FLOAT;
            return DXGI_FORMAT_R16_UINT;
        case 3u: // 8_8
            if (nfmt == 0u) return DXGI_FORMAT_R8G8_UNORM;
            if (nfmt == 1u) return DXGI_FORMAT_R8G8_SNORM;
            if (nfmt == 4u) return DXGI_FORMAT_R8G8_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R8G8_SINT;
            return DXGI_FORMAT_R8G8_UNORM;
        case 4u: // 32
            if (nfmt == 4u) return DXGI_FORMAT_R32_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R32_SINT;
            return DXGI_FORMAT_R32_FLOAT;
        case 5u: // 16_16
            if (nfmt == 0u) return DXGI_FORMAT_R16G16_UNORM;
            if (nfmt == 1u) return DXGI_FORMAT_R16G16_SNORM;
            if (nfmt == 4u) return DXGI_FORMAT_R16G16_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R16G16_SINT;
            return DXGI_FORMAT_R16G16_FLOAT;
        case 6u: // 10_11_11
        case 7u: // 11_11_10
            return DXGI_FORMAT_R11G11B10_FLOAT;
        case 8u: // 10_10_10_2
        case 9u: // 2_10_10_10
            return (nfmt == 4u) ? DXGI_FORMAT_R10G10B10A2_UINT : DXGI_FORMAT_R10G10B10A2_UNORM;
        case 10u: // 8_8_8_8
            if (nfmt == 0u) return DXGI_FORMAT_R8G8B8A8_UNORM;
            if (nfmt == 1u) return DXGI_FORMAT_R8G8B8A8_SNORM;
            if (nfmt == 4u) return DXGI_FORMAT_R8G8B8A8_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R8G8B8A8_SINT;
            return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 11u: // 32_32
            if (nfmt == 4u) return DXGI_FORMAT_R32G32_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R32G32_SINT;
            return DXGI_FORMAT_R32G32_FLOAT;
        case 12u: // 16_16_16_16
            if (nfmt == 0u) return DXGI_FORMAT_R16G16B16A16_UNORM;
            if (nfmt == 1u) return DXGI_FORMAT_R16G16B16A16_SNORM;
            if (nfmt == 4u) return DXGI_FORMAT_R16G16B16A16_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R16G16B16A16_SINT;
            return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 13u: // 32_32_32
            if (nfmt == 4u) return DXGI_FORMAT_R32G32B32_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R32G32B32_SINT;
            return DXGI_FORMAT_R32G32B32_FLOAT;
        case 14u: // 32_32_32_32
            if (nfmt == 4u) return DXGI_FORMAT_R32G32B32A32_UINT;
            if (nfmt == 5u) return DXGI_FORMAT_R32G32B32A32_SINT;
            return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default:
            return DXGI_FORMAT_UNKNOWN;
    }
}

void EncodeGfx10BufFormat(DXGI_FORMAT fmt, std::uint32_t& out_dfmt, std::uint32_t& out_nfmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8_UNORM: out_dfmt = 1u; out_nfmt = 0u; break;
        case DXGI_FORMAT_R8_UINT: out_dfmt = 1u; out_nfmt = 4u; break;
        case DXGI_FORMAT_R16_UNORM: out_dfmt = 2u; out_nfmt = 0u; break;
        case DXGI_FORMAT_R16_UINT: out_dfmt = 2u; out_nfmt = 4u; break;
        case DXGI_FORMAT_R16_FLOAT: out_dfmt = 2u; out_nfmt = 7u; break;
        case DXGI_FORMAT_R32_UINT: out_dfmt = 4u; out_nfmt = 4u; break;
        case DXGI_FORMAT_R32_SINT: out_dfmt = 4u; out_nfmt = 5u; break;
        case DXGI_FORMAT_R32_FLOAT: out_dfmt = 4u; out_nfmt = 7u; break;
        case DXGI_FORMAT_R16G16_FLOAT: out_dfmt = 5u; out_nfmt = 7u; break;
        case DXGI_FORMAT_R11G11B10_FLOAT: out_dfmt = 7u; out_nfmt = 7u; break;
        case DXGI_FORMAT_R10G10B10A2_UNORM: out_dfmt = 9u; out_nfmt = 0u; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM: out_dfmt = 10u; out_nfmt = 0u; break;
        case DXGI_FORMAT_R8G8B8A8_UINT: out_dfmt = 10u; out_nfmt = 4u; break;
        case DXGI_FORMAT_R32G32_FLOAT: out_dfmt = 11u; out_nfmt = 7u; break;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: out_dfmt = 12u; out_nfmt = 7u; break;
        case DXGI_FORMAT_R32G32B32A32_UINT: out_dfmt = 14u; out_nfmt = 4u; break;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: out_dfmt = 14u; out_nfmt = 7u; break;
        default: out_dfmt = 0u; out_nfmt = 0u; break;
    }
}

// AMD gfx10 unified 9-bit IMG_FORMAT (SQ_IMG_RSRC_WORD1[28:20])
DXGI_FORMAT DecodeGfx10ImgFormat(std::uint32_t img_fmt) noexcept {
    switch (img_fmt & 0x1FFu) {
        case 1u: return DXGI_FORMAT_R8_UNORM;
        case 2u: return DXGI_FORMAT_R8_SNORM;
        case 5u: return DXGI_FORMAT_R8_UINT;
        case 6u: return DXGI_FORMAT_R8_SINT;
        case 9u: return DXGI_FORMAT_R16_UNORM;
        case 10u: return DXGI_FORMAT_R16_SNORM;
        case 13u: return DXGI_FORMAT_R16_UINT;
        case 14u: return DXGI_FORMAT_R16_SINT;
        case 15u: return DXGI_FORMAT_R16_FLOAT;
        case 16u: return DXGI_FORMAT_R8G8_UNORM;
        case 17u: return DXGI_FORMAT_R8G8_SNORM;
        case 20u: return DXGI_FORMAT_R8G8_UINT;
        case 21u: return DXGI_FORMAT_R8G8_SINT;
        case 22u: return DXGI_FORMAT_R32_UINT;
        case 23u: return DXGI_FORMAT_R32_SINT;
        case 24u: return DXGI_FORMAT_R32_FLOAT;
        case 26u: return DXGI_FORMAT_R16G16_UNORM;
        case 27u: return DXGI_FORMAT_R16G16_SNORM;
        case 30u: return DXGI_FORMAT_R16G16_UINT;
        case 31u: return DXGI_FORMAT_R16G16_SINT;
        case 32u: return DXGI_FORMAT_R16G16_FLOAT;
        case 34u: return DXGI_FORMAT_R11G11B10_FLOAT;
        case 38u: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 42u: return DXGI_FORMAT_R10G10B10A2_UINT;
        case 44u: return DXGI_FORMAT_R32G32_UINT;
        case 45u: return DXGI_FORMAT_R32G32_SINT;
        case 46u: return DXGI_FORMAT_R32G32_FLOAT;
        case 48u: return DXGI_FORMAT_R16G16B16A16_UNORM;
        case 49u: return DXGI_FORMAT_R16G16B16A16_SNORM;
        case 52u: return DXGI_FORMAT_R16G16B16A16_UINT;
        case 53u: return DXGI_FORMAT_R16G16B16A16_SINT;
        case 54u: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case 56u: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 57u: return DXGI_FORMAT_R8G8B8A8_SNORM;
        case 60u: return DXGI_FORMAT_R8G8B8A8_UINT;
        case 61u: return DXGI_FORMAT_R8G8B8A8_SINT;
        case 62u: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case 67u: return DXGI_FORMAT_R32G32B32A32_UINT;
        case 68u: return DXGI_FORMAT_R32G32B32A32_SINT;
        case 69u: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        case 125u: return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
        case 131u: return DXGI_FORMAT_BC1_UNORM;
        case 132u: return DXGI_FORMAT_BC1_UNORM_SRGB;
        case 133u: return DXGI_FORMAT_BC2_UNORM;
        case 134u: return DXGI_FORMAT_BC2_UNORM_SRGB;
        case 135u: return DXGI_FORMAT_BC3_UNORM;
        case 136u: return DXGI_FORMAT_BC3_UNORM_SRGB;
        case 137u: return DXGI_FORMAT_BC4_UNORM;
        case 138u: return DXGI_FORMAT_BC4_SNORM;
        case 139u: return DXGI_FORMAT_BC5_UNORM;
        case 140u: return DXGI_FORMAT_BC5_SNORM;
        case 141u: return DXGI_FORMAT_BC6H_UF16;
        case 142u: return DXGI_FORMAT_BC6H_SF16;
        case 143u: return DXGI_FORMAT_BC7_UNORM;
        case 144u: return DXGI_FORMAT_BC7_UNORM_SRGB;
        default: return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
}

std::uint32_t EncodeGfx10ImgFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_R8_UNORM: return 1u;
        case DXGI_FORMAT_R16_UNORM: return 9u;
        case DXGI_FORMAT_R16_FLOAT: return 15u;
        case DXGI_FORMAT_R8G8_UNORM: return 16u;
        case DXGI_FORMAT_R32_UINT: return 22u;
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_D32_FLOAT: return 24u;
        case DXGI_FORMAT_R16G16_FLOAT: return 32u;
        case DXGI_FORMAT_R11G11B10_FLOAT: return 34u;
        case DXGI_FORMAT_R10G10B10A2_UNORM: return 38u;
        case DXGI_FORMAT_R32G32_FLOAT: return 46u;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return 54u;
        case DXGI_FORMAT_R8G8B8A8_UNORM: return 56u;
        case DXGI_FORMAT_R8G8B8A8_UINT: return 60u;
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return 62u;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return 69u;
        case DXGI_FORMAT_BC1_UNORM: return 131u;
        case DXGI_FORMAT_BC1_UNORM_SRGB: return 132u;
        case DXGI_FORMAT_BC3_UNORM: return 135u;
        case DXGI_FORMAT_BC4_UNORM: return 137u;
        case DXGI_FORMAT_BC5_UNORM: return 139u;
        case DXGI_FORMAT_BC6H_UF16: return 141u;
        case DXGI_FORMAT_BC7_UNORM: return 143u;
        case DXGI_FORMAT_BC7_UNORM_SRGB: return 144u;
        default: return 56u;
    }
}

D3D12_TEXTURE_ADDRESS_MODE DecodeGfx10ClampMode(std::uint32_t clamp_val) noexcept {
    switch (clamp_val & 0x7u) {
        case 0u: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        case 1u: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 2u: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case 3u: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        case 6u:
        case 7u: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}

std::uint32_t EncodeGfx10ClampMode(D3D12_TEXTURE_ADDRESS_MODE mode) noexcept {
    switch (mode) {
        case D3D12_TEXTURE_ADDRESS_MODE_WRAP: return 0u;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR: return 1u;
        case D3D12_TEXTURE_ADDRESS_MODE_CLAMP: return 2u;
        case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE: return 3u;
        case D3D12_TEXTURE_ADDRESS_MODE_BORDER: return 6u;
        default: return 2u;
    }
}

bool PsvMatchesRsrcClass(std::uint32_t psv_type, std::uint32_t rsrc_class) noexcept {
    const auto pt = static_cast<PsvResourceType>(psv_type);
    if (rsrc_class == 0x300u || rsrc_class == 0x100u) {
        return pt == PsvResourceType::SrvTyped || pt == PsvResourceType::SrvRaw || pt == PsvResourceType::SrvStructured;
    }
    if (rsrc_class == 0x302u || rsrc_class == 0x002u) {
        return pt == PsvResourceType::Cbv;
    }
    if (rsrc_class == 0x303u) {
        return pt == PsvResourceType::UavTyped || pt == PsvResourceType::UavRaw ||
               pt == PsvResourceType::UavStructured || pt == PsvResourceType::UavStructuredWithCounter;
    }
    if (rsrc_class == 0x401u) {
        return pt == PsvResourceType::Sampler;
    }
    return false;
}

} // namespace

const ScarlettTableBinding* ScarlettRootAbi::FindTableBinding(std::uint32_t table_sgpr,
                                                              std::uint32_t dword_offset) const noexcept {
    for (const auto& b : table_bindings) {
        if (b.table_ptr_sgpr == table_sgpr && b.table_dword_offset == dword_offset) {
            return &b;
        }
    }
    return nullptr;
}

const ScarlettRootDescriptor* ScarlettRootAbi::FindRootDescriptorBySgpr(std::uint32_t start_sgpr) const noexcept {
    for (const auto& r : root_descriptors) {
        if (r.start_sgpr == start_sgpr) {
            return &r;
        }
    }
    return nullptr;
}

const ScarlettRootTableParam* ScarlettRootAbi::FindRootTableBySgpr(std::uint32_t table_sgpr) const noexcept {
    for (const auto& rt : root_tables) {
        if (rt.table_ptr_sgpr == table_sgpr) {
            return &rt;
        }
    }
    return nullptr;
}

const ScarlettRootConstantRange* ScarlettRootAbi::FindRootConstantByReg(std::uint32_t space,
                                                                        std::uint32_t shader_reg) const noexcept {
    for (const auto& rc : root_constants) {
        if (rc.register_space == space && rc.shader_register == shader_reg) {
            return &rc;
        }
    }
    return nullptr;
}

static bool DetectSpilledUserData(const ScarlettRootAbi& abi) noexcept {
    if (abi.compute_user_sgprs < 2u) return false;
    std::uint32_t min_spilled = UINT32_MAX;
    auto consider = [&](std::uint32_t sgpr, std::uint32_t count) noexcept {
        if (count > 0u && sgpr >= abi.compute_user_sgprs && sgpr < min_spilled) {
            min_spilled = sgpr;
        }
    };
    for (const auto& rc : abi.root_constants) consider(rc.start_sgpr, rc.num_dwords);
    for (const auto& rd : abi.root_descriptors) consider(rd.start_sgpr, 2u);
    for (const auto& rt : abi.root_tables) consider(rt.table_ptr_sgpr, 1u);
    return min_spilled == 16u;
}

bool ParseFssmModule(const std::uint8_t* fssm_bytes,
                     std::size_t fssm_size,
                     const std::vector<PsvResourceBinding>& psv_resources,
                     ScarlettRootAbi& out_abi,
                     std::vector<std::uint32_t>& out_isa_words,
                     std::uint32_t user_sgpr_base) noexcept {
    out_abi = ScarlettRootAbi{};
    out_isa_words.clear();
    if (!fssm_bytes || fssm_size < 0x140u || std::memcmp(fssm_bytes, "FSSM", 4) != 0) {
        return false;
    }

    constexpr std::uint64_t kInvalidOffset = 0xDEADBEEFDEADBEEFULL;
    std::int32_t active_slot = -1;
    std::uint64_t sh = 0ULL;
    for (std::int32_t idx = 0; idx < 12; ++idx) {
        const std::uint64_t cand = ReadU64(fssm_bytes + 0x18u + static_cast<std::size_t>(idx) * 8u);
        if (cand != 0ULL && cand != kInvalidOffset && cand + 0x80u <= fssm_size) {
            active_slot = idx;
            sh = cand;
            break;
        }
    }
    if (active_slot < 0) {
        return false;
    }

    const std::uint64_t code_off = ReadU64(fssm_bytes + sh + 0x10u);
    const std::uint64_t code_sz = ReadU64(fssm_bytes + sh + 0x18u);
    const std::uint32_t stage_flags = ReadU32(fssm_bytes + sh + 0x24u);
    const std::uint64_t meta_off = ReadU64(fssm_bytes + sh + 0x38u);
    const std::uint64_t rsrc_off = ReadU64(fssm_bytes + sh + 0x40u);
    const std::uint32_t meta_cnt = ReadU32(fssm_bytes + sh + 0x48u);
    const std::uint32_t rsrc_cnt = ReadU32(fssm_bytes + sh + 0x4Cu);
    const std::uint32_t lds_bytes = ReadU32(fssm_bytes + sh + 0x5Cu);
    const std::uint64_t str_off = ReadU64(fssm_bytes + sh + 0x70u);

    const std::uint64_t code_abs = 0x10ULL + code_off;
    if (code_sz < 28ULL || (code_sz & 3ULL) != 0ULL || code_abs + code_sz > fssm_size) {
        return false;
    }

    // 1. Exakter ISA-Slice aus [code_abs, code_abs + code_sz): 0xD580-Hash-Praeambel ueberspringen,
    //    aber NICHT beim ersten s_endpgm (0xBF810000) abbrechen (46 Multi-s_endpgm-Shader + 24 s_getpc-Konstantenpools!).
    const std::size_t total_code_dwords = static_cast<std::size_t>(code_sz / 4ULL);
    std::size_t isa_start = 0u;
    for (std::size_t k = 0u; k + 3u <= (std::min<std::size_t>)(16u, total_code_dwords); ++k) {
        const std::uint32_t w = ReadU32(fssm_bytes + code_abs + k * 4u);
        if ((w >> 16) == 0xD580u) {
            isa_start = k + 3u;
            while (isa_start + 3u <= total_code_dwords &&
                   (ReadU32(fssm_bytes + code_abs + isa_start * 4u) >> 16) == 0xD580u) {
                isa_start += 3u;
            }
            break;
        }
    }
    // PKT-33 (RA S-06): the end marks (s_code_end padding 0xBF9F0000, a secondary 0xD580 preamble) are looked for at
    // instruction boundaries of the program, never inside a literal; behind its final s_endpgm (the s_getpc constant
    // pool, data without instructions) at each dword as before. Before, a literal equal to a mark cut the program.
    std::vector<std::uint32_t> all_words;
    all_words.reserve(total_code_dwords - (std::min)(isa_start, total_code_dwords));
    for (std::size_t i = isa_start; i < total_code_dwords; ++i) all_words.push_back(ReadU32(fssm_bytes + code_abs + i * 4u));
    std::size_t cut = all_words.size();
    std::size_t code_end = 0u;
    for (const auto& ins : DecodeRdna2Program(all_words, (stage_flags & 0x20u) != 0u)) {
        const std::size_t at = ins.pc_dword;
        if (at >= all_words.size()) break;
        const std::uint32_t w = all_words[at];
        if (w == 0xBF9F0000u || (at > 0u && (w >> 16) == 0xD580u)) {
            cut = at;
            break;
        }
        code_end = (std::min)(all_words.size(), at + (std::max<std::size_t>)(1u, ins.word_count));
    }
    if (cut == all_words.size()) {
        for (std::size_t i = code_end; i < all_words.size(); ++i) {
            const std::uint32_t w = all_words[i];
            if (w == 0xBF9F0000u || (i > 0u && (w >> 16) == 0xD580u)) {
                cut = i;
                break;
            }
        }
    }
    out_isa_words.assign(all_words.begin(), all_words.begin() + static_cast<std::ptrdiff_t>(cut));
    if (out_isa_words.empty()) {
        return false;
    }

    out_abi.has_fssm_abi = true;
    out_abi.is_wave32 = (stage_flags & 0x20u) != 0u;
    out_abi.lds_byte_size = lds_bytes;
    out_abi.active_stage_slot = active_slot;
    if (active_slot == 11) {
        // Compute StageHeader +0x88: real COMPUTE_PGM_RSRC2; +0x24 Bits [20:16] fallback for synthetic unit tests
        std::uint32_t user_sgprs = (stage_flags >> 16) & 0x1Fu;
        std::uint8_t tgid_mask = 0x7u;
        if (sh + 0x98ULL <= fssm_size && sh + 0x98ULL <= code_abs) {
            const std::uint32_t rsrc2 = ReadU32(fssm_bytes + sh + 0x88u);
            if (rsrc2 != 0u && rsrc2 != 0xDEADBEEFu) {
                out_abi.compute_pgm_rsrc2 = rsrc2;
                user_sgprs = (rsrc2 >> 1) & 0x1Fu;
                tgid_mask = static_cast<std::uint8_t>((rsrc2 >> 7) & 0x7u);
            }
        }
        out_abi.compute_user_sgprs = static_cast<std::uint8_t>(user_sgprs);
        out_abi.compute_tgid_mask = tgid_mask;
        if (user_sgprs > 0u && tgid_mask != 0u) {
            out_abi.compute_gid_sgpr = static_cast<std::int32_t>(user_sgprs);
            const std::uint32_t n_gid = ((tgid_mask & 1u) ? 1u : 0u) +
                                        ((tgid_mask & 2u) ? 1u : 0u) +
                                        ((tgid_mask & 4u) ? 1u : 0u);
            out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, user_sgprs + n_gid);
        }
    }

    // 1b. Pixel-Shader-spezifische SPI-Hardware-Register & attr->ISG1-Zuordnung (active_slot == 5)
    if (active_slot == 5 && sh + 0x1A0ULL <= fssm_size) {
        const std::uint32_t attr_cnt = ReadU32(fssm_bytes + sh + 0x188u);
        out_abi.spi_ps_input_ena = ReadU32(fssm_bytes + sh + 0x194u);
        out_abi.spi_ps_input_addr = ReadU32(fssm_bytes + sh + 0x198u);
        const std::uint32_t capped = (std::min<std::uint32_t>)(attr_cnt, 32u);
        if (sh + 0x88ULL + static_cast<std::uint64_t>(capped) * 8ULL <= fssm_size) {
            out_abi.has_ps_attribute_table = capped == attr_cnt;
            out_abi.ps_attr_to_isg_reg.resize(capped);
            for (std::uint32_t a = 0u; a < capped; ++a) {
                const std::uint32_t entry_w0 = ReadU32(fssm_bytes + sh + 0x88u + static_cast<std::size_t>(a) * 8u);
                out_abi.ps_attr_to_isg_reg[a] = static_cast<std::uint8_t>((entry_w0 >> 8) & 0xFFu);
                const auto reg = out_abi.ps_attr_to_isg_reg[a];
                const auto flags = fssm_bytes[sh + 0x8Fu + static_cast<std::size_t>(a) * 8u];
                if (reg < 32u && (flags & 0x18u) == 0x18u) out_abi.packed_varying_reg_mask |= 1u << reg;
            }
        }
    }

    // The 32 six-byte VS/MS export records precede their count. A packed
    // parameter occupies one physical slot even when it represents two logical rows.
    if ((active_slot == 4 || active_slot == 8) && sh + 0x1F0u <= fssm_size &&
        sh + 0x1F0u <= code_abs) {
        const auto count = ReadU32(fssm_bytes + sh + 0x1ECu);
        if (count && count <= 32u) {
            std::vector<std::uint8_t> regs(count, 0xFFu);
            std::uint32_t packed = 0;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto* record = fssm_bytes + sh + 0x12Cu + 6u * i;
                const auto reg = record[1], slot = record[2];
                if (reg >= 32u || slot >= count || regs[slot] != 0xFFu) break;
                regs[slot] = reg;
                if ((record[5] & 3u) == 3u) packed |= 1u << reg;
            }
            if (std::find(regs.begin(), regs.end(), 0xFFu) == regs.end()) {
                out_abi.export_to_osg_reg = std::move(regs);
                out_abi.packed_varying_reg_mask = packed;
            }
        }
    }

    // 2. Debug-Entrypoint-Name extrahieren (bei str_abs + 0x12 liegt uint16_t name_len + ASCII-Name)
    const std::uint64_t str_abs = 0x10ULL + str_off;
    if (str_off != kInvalidOffset && str_abs + 20ULL <= fssm_size) {
        const std::uint16_t nlen = ReadU16(fssm_bytes + str_abs + 18u);
        if (nlen > 0u && nlen <= 256u && str_abs + 20ULL + nlen <= fssm_size) {
            out_abi.debug_entry_name.assign(
                reinterpret_cast<const char*>(fssm_bytes + str_abs + 20u), nlen);
        }
    }

    // 3. RSRC-Tabelle parsen & ueber PSV0 Register-Spaces + ResourceKinds zuordnen
    std::map<std::uint32_t, std::uint32_t> root_param_to_space;
    struct RawRsrcEntry {
        std::uint32_t rclass;
        std::uint32_t dword_off;
        std::uint32_t reg;
        std::uint32_t stride_or_dim;
        std::uint32_t root_idx;
        std::uint32_t sgpr;
        std::uint32_t desc_dwords;
    };
    std::vector<RawRsrcEntry> raw_rsrcs;
    const std::uint64_t rsrc_abs = 0x10ULL + rsrc_off;
    if (rsrc_cnt > 0u && rsrc_cnt <= 512u && rsrc_off != kInvalidOffset &&
        rsrc_abs + static_cast<std::uint64_t>(rsrc_cnt) * 20ULL <= fssm_size) {
        raw_rsrcs.reserve(rsrc_cnt);
        for (std::uint32_t r = 0u; r < rsrc_cnt; ++r) {
            const std::uint8_t* p = fssm_bytes + rsrc_abs + static_cast<std::size_t>(r) * 20u;
            const std::uint32_t packed = ReadU32(p + 16u);
            RawRsrcEntry e{};
            e.rclass = ReadU32(p + 0u);
            e.dword_off = ReadU32(p + 4u);
            e.reg = ReadU32(p + 8u);
            e.stride_or_dim = ReadU32(p + 12u);
            e.root_idx = (packed >> 16) & 0xFFFFu;
            e.sgpr = user_sgpr_base + ((packed >> 8) & 0xFFu);
            e.desc_dwords = packed & 0xFFu;
            raw_rsrcs.push_back(e);

            if (e.rclass == 0x300u || e.rclass == 0x302u || e.rclass == 0x303u) {
                const PsvResourceBinding* unique_match = nullptr;
                std::uint32_t match_cnt = 0u;
                for (const auto& psv : psv_resources) {
                    if (PsvMatchesRsrcClass(psv.res_type, e.rclass) &&
                        e.reg >= psv.lower_bound && e.reg <= psv.upper_bound) {
                        unique_match = &psv;
                        ++match_cnt;
                    }
                }
                if (match_cnt == 1u && unique_match) {
                    root_param_to_space[e.root_idx] = unique_match->space;
                }
            }
        }
    }

    for (const auto& e : raw_rsrcs) {
        if (e.rclass == 0x300u || e.rclass == 0x302u || e.rclass == 0x303u) {
            ScarlettTableBinding tb{};
            tb.rsrc_class = e.rclass;
            tb.shader_register = e.reg;
            tb.root_param_index = e.root_idx;
            tb.table_ptr_sgpr = e.sgpr;
            tb.table_dword_offset = e.dword_off;
            tb.descriptor_dwords = (e.desc_dwords == 8u) ? 8u : 4u;
            tb.stride_or_dim = e.stride_or_dim;

            auto sp_it = root_param_to_space.find(e.root_idx);
            const bool has_hint = (sp_it != root_param_to_space.end());
            const std::uint32_t hint_space = has_hint ? sp_it->second : 0u;

            const PsvResourceBinding* matched = nullptr;
            for (const auto& psv : psv_resources) {
                if (!PsvMatchesRsrcClass(psv.res_type, e.rclass)) continue;
                if (e.reg < psv.lower_bound || e.reg > psv.upper_bound) continue;
                if (!matched || (has_hint && psv.space == hint_space)) {
                    matched = &psv;
                    if (has_hint && psv.space == hint_space) break;
                }
            }
            if (matched) {
                tb.psv_res_type = matched->res_type;
                tb.psv_res_kind = matched->res_kind;
                tb.register_space = matched->space;
            } else {
                tb.register_space = hint_space;
                if (e.rclass == 0x302u) tb.psv_res_type = static_cast<std::uint32_t>(PsvResourceType::Cbv);
                else if (e.rclass == 0x303u) {
                    tb.psv_res_type = (tb.descriptor_dwords == 8u)
                                          ? static_cast<std::uint32_t>(PsvResourceType::UavTyped)
                                          : static_cast<std::uint32_t>(PsvResourceType::UavRaw);
                } else {
                    tb.psv_res_type = (tb.descriptor_dwords == 8u)
                                          ? static_cast<std::uint32_t>(PsvResourceType::SrvTyped)
                                          : static_cast<std::uint32_t>(PsvResourceType::SrvRaw);
                }
            }
            out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, tb.table_ptr_sgpr + 1u);
            out_abi.table_bindings.push_back(tb);
            if (!out_abi.FindRootTableBySgpr(tb.table_ptr_sgpr)) {
                out_abi.root_tables.push_back({tb.root_param_index, tb.table_ptr_sgpr, false});
            }
        } else if (e.rclass == 0x100u || e.rclass == 0x102u || e.rclass == 0x103u) {
            if (!out_abi.FindRootDescriptorBySgpr(e.sgpr)) {
                ScarlettRootDescriptor rd{};
                rd.kind = (e.rclass == 0x102u) ? ScarlettRootDescKind::RootCbv
                        : ((e.rclass == 0x103u) ? ScarlettRootDescKind::RootUav : ScarlettRootDescKind::RootSrv);
                rd.shader_register = e.reg;
                rd.root_param_index = e.root_idx;
                rd.start_sgpr = e.sgpr;
                for (const auto& psv : psv_resources) {
                    if (PsvMatchesRsrcClass(psv.res_type, e.rclass) &&
                        e.reg >= psv.lower_bound && e.reg <= psv.upper_bound) {
                        rd.register_space = psv.space;
                        break;
                    }
                }
                out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, rd.start_sgpr + 2u);
                out_abi.root_descriptors.push_back(rd);
            }
        } else if (e.rclass == 0x401u) {
            ScarlettStaticSampler ss{};
            ss.sampler_register = e.reg;
            for (const auto& psv : psv_resources) {
                if (static_cast<PsvResourceType>(psv.res_type) == PsvResourceType::Sampler &&
                    e.reg >= psv.lower_bound && e.reg <= psv.upper_bound) {
                    ss.register_space = psv.space;
                    break;
                }
            }
            out_abi.static_samplers.push_back(ss);
        }
    }

    // 4. META-Tabelle parsen (RootConstants, RootSRV/UAV, DescriptorTable-SGPRs, Bindless-Heap-Basen)
    const std::uint64_t meta_abs = 0x10ULL + meta_off;
    if (meta_cnt > 0u && meta_cnt <= 1024u && meta_off != kInvalidOffset &&
        meta_abs + static_cast<std::uint64_t>(meta_cnt) * 20ULL <= fssm_size) {
        out_abi.has_meta_section = true;
        for (std::uint32_t m = 0u; m < meta_cnt; ++m) {
            const std::uint8_t* p = fssm_bytes + meta_abs + static_cast<std::size_t>(m) * 20u;
            const std::uint32_t kind = ReadU32(p + 0u);
            const std::uint32_t f1 = ReadU32(p + 4u);
            const std::uint32_t f2 = ReadU32(p + 8u);
            const std::uint32_t f3 = ReadU32(p + 12u);
            const std::uint32_t f4 = ReadU32(p + 16u);
            (void)f1;

            if (kind == 0u && f2 > 0u && f2 <= 64u) {
                ScarlettRootConstantRange rc{};
                rc.shader_register = f3;
                rc.root_param_index = (f4 >> 8) & 0xFFFFu;
                rc.start_sgpr = user_sgpr_base + (f4 & 0xFFu);
                rc.num_dwords = f2;
                for (const auto& psv : psv_resources) {
                    if (static_cast<PsvResourceType>(psv.res_type) == PsvResourceType::Cbv &&
                        f3 >= psv.lower_bound && f3 <= psv.upper_bound) {
                        rc.register_space = psv.space;
                        break;
                    }
                }
                out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, rc.start_sgpr + rc.num_dwords);
                out_abi.root_constants.push_back(rc);
            } else if ((kind == 1u || kind == 2u) && f2 >= 2u) {
                const std::uint32_t rd_sgpr = user_sgpr_base + (f4 & 0xFFu);
                if (!out_abi.FindRootDescriptorBySgpr(rd_sgpr)) {
                    ScarlettRootDescriptor rd{};
                    rd.kind = (kind == 1u) ? ScarlettRootDescKind::RootSrv : ScarlettRootDescKind::RootUav;
                    rd.shader_register = f3;
                    rd.root_param_index = (f4 >> 8) & 0xFFFFu;
                    rd.start_sgpr = rd_sgpr;
                    for (const auto& psv : psv_resources) {
                        const auto pt = static_cast<PsvResourceType>(psv.res_type);
                        const bool ok = (kind == 1u)
                                            ? (pt == PsvResourceType::SrvRaw || pt == PsvResourceType::SrvStructured || pt == PsvResourceType::SrvTyped)
                                            : (pt == PsvResourceType::UavRaw || pt == PsvResourceType::UavStructured || pt == PsvResourceType::Cbv);
                        if (ok && f3 >= psv.lower_bound && f3 <= psv.upper_bound) {
                            rd.register_space = psv.space;
                            if (pt == PsvResourceType::Cbv) rd.kind = ScarlettRootDescKind::RootCbv;
                            break;
                        }
                    }
                    out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, rd.start_sgpr + 2u);
                    out_abi.root_descriptors.push_back(rd);
                }
            } else if (kind == 3u) {
                const std::uint32_t tbl_root = (f4 >> 8) & 0xFFFFu;
                const std::uint32_t tbl_sgpr = user_sgpr_base + (f4 & 0xFFu);
                out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, tbl_sgpr + 1u);
                if (!out_abi.FindRootTableBySgpr(tbl_sgpr)) {
                    out_abi.root_tables.push_back({tbl_root, tbl_sgpr, false});
                }
            } else if (kind == 4u) {
                for (auto& ss : out_abi.static_samplers) {
                    if (ss.sampler_register == f3) {
                        ss.encoded_flags = f4;
                    }
                }
            } else if (kind == 5u) {
                const std::int32_t k5_sgpr = static_cast<std::int32_t>(user_sgpr_base + (f4 & 0xFFu));
                if (active_slot == 11 && out_abi.compute_gid_sgpr < 0) {
                    // Synthetische Test-FSSM-Module ohne gesetztes USER_SGPR_COUNT in StageHeader+0x24
                    out_abi.compute_gid_sgpr = k5_sgpr;
                    out_abi.max_abi_sgpr_used =
                        (std::max)(out_abi.max_abi_sgpr_used, static_cast<std::uint32_t>(k5_sgpr) + 3u);
                } else {
                    out_abi.bindless_res_heap_sgpr = k5_sgpr;
                    out_abi.max_abi_sgpr_used =
                        (std::max)(out_abi.max_abi_sgpr_used, static_cast<std::uint32_t>(k5_sgpr) + 1u);
                }
            } else if (kind == 6u) {
                out_abi.bindless_samp_heap_sgpr = static_cast<std::int32_t>(user_sgpr_base + (f4 & 0xFFu));
                out_abi.max_abi_sgpr_used =
                    (std::max)(out_abi.max_abi_sgpr_used, static_cast<std::uint32_t>(out_abi.bindless_samp_heap_sgpr) + 1u);
            }
        }
    }

    if (active_slot == 11) {
        out_abi.has_spilled_user_data = DetectSpilledUserData(out_abi);
    }
    return true;
}

bool ResolveFspxHeapBases(ScarlettRootAbi& abi, const PipelineRootLayout& layout) noexcept {
    if (!abi.has_fssm_abi || !abi.has_meta_section || abi.bindless_res_heap_sgpr >= 0 ||
        abi.bindless_samp_heap_sgpr >= 0 || layout.param_dwords.empty() || abi.compute_user_sgprs == 0u)
        return false;
    const std::size_t n = layout.param_dwords.size();
    std::vector<std::uint32_t> offset(n + 1u, 0u);
    for (std::size_t i = 0; i < n; ++i) offset[i + 1u] = offset[i] + layout.param_dwords[i];
    // Every root parameter record must start at its dword offset from one common user-data base.
    std::int64_t base = -1;
    bool consistent = true;
    const auto check = [&](std::uint32_t param, std::uint32_t sgpr) {
        if (param >= n) {
            consistent = false;
            return;
        }
        const std::int64_t b = static_cast<std::int64_t>(sgpr) - offset[param];
        if (base < 0) base = b;
        else if (b != base) consistent = false;
    };
    for (const auto& rt : abi.root_tables) check(rt.root_param_index, rt.table_ptr_sgpr);
    for (const auto& rc : abi.root_constants) check(rc.root_param_index, rc.start_sgpr);
    for (const auto& rd : abi.root_descriptors) check(rd.root_param_index, rd.start_sgpr);
    if (!consistent || base < 0) return false;
    std::uint32_t next = static_cast<std::uint32_t>(base) + offset[n];
    const std::int32_t res = layout.resource_heap_indexed ? static_cast<std::int32_t>(next++) : -1;
    const std::int32_t smp = layout.sampler_heap_indexed ? static_cast<std::int32_t>(next++) : -1;
    if (next != abi.compute_user_sgprs) return false;
    if ((abi.uses_resource_heap && res < 0) || (abi.uses_sampler_heap && smp < 0)) return false;
    for (auto& rc : abi.root_constants)
        rc.num_dwords = (std::min)(rc.num_dwords, static_cast<std::uint32_t>(layout.param_dwords[rc.root_param_index]));
    if (abi.uses_resource_heap) abi.bindless_res_heap_sgpr = res;
    if (abi.uses_sampler_heap) abi.bindless_samp_heap_sgpr = smp;
    return true;
}

bool IsCompleteFspxSection7RecordStream(const std::uint8_t* sec7_bytes, std::size_t sec7_size) noexcept {
    // Layout observed on all 2726 loose FSPX compute programs of the title: header tag 0x403,
    // dword 1 = section size - 20, then 8-dword records from dword 6 in the order
    // 0x41 (resource/root binding)*, 0x42 (bind info)*, and exactly one 0x43 footer at the end.
    if (!sec7_bytes || sec7_size < 24u + 32u || (sec7_size % 4u) != 0u) return false;
    if (ReadU32(sec7_bytes) != 0x403u || ReadU32(sec7_bytes + 4u) != sec7_size - 20u) return false;
    const std::size_t n_dw = sec7_size / 4u;
    if ((n_dw - 6u) % 8u != 0u) return false;
    std::uint32_t phase = 0x41u;
    for (std::size_t idx = 6u; idx < n_dw; idx += 8u) {
        const std::uint32_t tag = ReadU32(sec7_bytes + idx * 4u);
        if (tag < phase || tag > 0x43u) return false;
        phase = tag;
        const bool last = idx + 8u == n_dw;
        if ((tag == 0x43u) != last) return false;
    }
    return phase == 0x43u;
}

bool ParseFspxSection7Abi(const std::uint8_t* sec7_bytes,
                          std::size_t sec7_size,
                          std::uint32_t compute_pgm_rsrc2,
                          bool is_wave32,
                          std::uint32_t lds_byte_size,
                          const std::vector<PsvResourceBinding>& psv_resources,
                          ScarlettRootAbi& out_abi) noexcept {
    out_abi.is_wave32 = is_wave32;
    out_abi.lds_byte_size = lds_byte_size;
    out_abi.compute_pgm_rsrc2 = compute_pgm_rsrc2;
    if (!sec7_bytes || sec7_size < 24u) return false;
    const std::size_t n_dw = sec7_size / 4u;
    if (ReadU32(sec7_bytes) != 0x403u) return false;

    out_abi.has_fssm_abi = true;
    // The 0x41 records are the complete root parameter map of a loose compute program
    // (the FSSM META table equivalent) only when the record stream is intact.
    out_abi.has_meta_section = IsCompleteFspxSection7RecordStream(sec7_bytes, sec7_size);
    const std::uint32_t user_sgprs = (compute_pgm_rsrc2 >> 1) & 0x1Fu;
    const std::uint8_t tgid_mask = static_cast<std::uint8_t>((compute_pgm_rsrc2 >> 7) & 0x7u);
    out_abi.compute_user_sgprs = static_cast<std::uint8_t>(user_sgprs);
    out_abi.compute_tgid_mask = tgid_mask;
    if (tgid_mask != 0u) {
        out_abi.compute_gid_sgpr = static_cast<std::int32_t>(user_sgprs);
        const std::uint32_t n_gid = ((tgid_mask & 1u) ? 1u : 0u) +
                                    ((tgid_mask & 2u) ? 1u : 0u) +
                                    ((tgid_mask & 4u) ? 1u : 0u);
        out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, user_sgprs + n_gid);
    }

    // Ab Dword 6 liegen 8-Dword-Datensaetze mit Tag 0x41 (RSRC/RootDesc), 0x42 (Bind-Info), 0x43 (Footer).
    for (std::size_t idx = 6u; idx + 8u <= n_dw; idx += 8u) {
        const std::uint8_t* p = sec7_bytes + idx * 4u;
        const std::uint32_t tag = ReadU32(p + 0u);
        if (tag != 0x41u) continue;
        const std::uint32_t rclass = ReadU32(p + 4u);
        const std::uint32_t dword_off = ReadU32(p + 8u);
        const std::uint32_t reg = ReadU32(p + 12u);
        const std::uint32_t stride_or_dim = ReadU32(p + 16u);
        const std::uint32_t packed = ReadU32(p + 20u);
        const std::uint32_t root_idx = (packed >> 16) & 0xFFFFu;
        const std::uint32_t sgpr = (packed >> 8) & 0xFFu;
        const std::uint32_t desc_dwords = packed & 0xFFu;

        if (rclass == 0x300u || rclass == 0x302u || rclass == 0x303u) {
            ScarlettTableBinding tb{};
            tb.rsrc_class = rclass;
            tb.shader_register = reg;
            tb.root_param_index = root_idx;
            tb.table_ptr_sgpr = sgpr;
            tb.table_dword_offset = dword_off;
            tb.descriptor_dwords = (desc_dwords == 8u) ? 8u : 4u;
            tb.stride_or_dim = stride_or_dim;
            for (const auto& psv : psv_resources) {
                if (PsvMatchesRsrcClass(psv.res_type, rclass) &&
                    reg >= psv.lower_bound && reg <= psv.upper_bound) {
                    tb.psv_res_type = psv.res_type;
                    tb.psv_res_kind = psv.res_kind;
                    tb.register_space = psv.space;
                    break;
                }
            }
            if (tb.psv_res_type == 0u) {
                if (rclass == 0x302u) tb.psv_res_type = static_cast<std::uint32_t>(PsvResourceType::Cbv);
                else if (rclass == 0x303u) {
                    tb.psv_res_type = (tb.descriptor_dwords == 8u)
                                          ? static_cast<std::uint32_t>(PsvResourceType::UavTyped)
                                          : static_cast<std::uint32_t>(PsvResourceType::UavRaw);
                } else {
                    tb.psv_res_type = (tb.descriptor_dwords == 8u)
                                          ? static_cast<std::uint32_t>(PsvResourceType::SrvTyped)
                                          : static_cast<std::uint32_t>(PsvResourceType::SrvRaw);
                }
            }
            out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, sgpr + 1u);
            out_abi.table_bindings.push_back(tb);
            if (!out_abi.FindRootTableBySgpr(sgpr)) {
                out_abi.root_tables.push_back({root_idx, sgpr, false});
            }
        } else if (rclass == 0x100u || rclass == 0x102u || rclass == 0x103u || rclass == 0x002u) {
            if (rclass == 0x002u && desc_dwords > 0u) {
                ScarlettRootConstantRange rc{};
                rc.shader_register = reg;
                rc.root_param_index = root_idx;
                rc.start_sgpr = sgpr;
                rc.num_dwords = desc_dwords;
                out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, sgpr + desc_dwords);
                out_abi.root_constants.push_back(rc);
            } else {
                ScarlettRootDescriptor rd{};
                rd.kind = (rclass == 0x102u) ? ScarlettRootDescKind::RootCbv
                        : ((rclass == 0x103u) ? ScarlettRootDescKind::RootUav : ScarlettRootDescKind::RootSrv);
                rd.shader_register = reg;
                rd.root_param_index = root_idx;
                rd.start_sgpr = sgpr;
                for (const auto& psv : psv_resources) {
                    if (reg >= psv.lower_bound && reg <= psv.upper_bound) {
                        const auto pt = static_cast<PsvResourceType>(psv.res_type);
                        if ((rclass == 0x102u && pt == PsvResourceType::Cbv) ||
                            (rclass == 0x100u && (pt == PsvResourceType::SrvRaw || pt == PsvResourceType::SrvStructured)) ||
                            (rclass == 0x103u && (pt == PsvResourceType::UavRaw || pt == PsvResourceType::UavStructured))) {
                            rd.register_space = psv.space;
                            break;
                        }
                    }
                }
                out_abi.max_abi_sgpr_used = (std::max)(out_abi.max_abi_sgpr_used, sgpr + 2u);
                out_abi.root_descriptors.push_back(rd);
            }
        } else if (rclass == 0x401u) {
            ScarlettStaticSampler ss{};
            ss.sampler_register = reg;
            out_abi.static_samplers.push_back(ss);
        }
    }
    // 0x42 records list the resources the program uses. Dword 2 packs the DXIL resource kind
    // (bits 31:16), the class (bits 15:8: 0 SRV, 1 UAV, 2 CBV, 3 sampler) and the binding form
    // (bits 7:0: 1 register range, 2 descriptor-heap index); dword 3 is the register. Loose programs
    // carry no PSV, so these records are their only source of the resource kind. On all 2726 loose
    // compute programs of the title every register-bound record names a 0x41 table binding of the
    // same class and register, and its kind agrees with the descriptor size and stride there.
    for (std::size_t idx = 6u; idx + 8u <= n_dw; idx += 8u) {
        const std::uint8_t* p = sec7_bytes + idx * 4u;
        if (ReadU32(p + 0u) != 0x42u) continue;
        const std::uint32_t info = ReadU32(p + 8u);
        const std::uint32_t reg = ReadU32(p + 12u);
        const std::uint32_t kind = info >> 16;
        const std::uint32_t cls = (info >> 8) & 0xFFu;
        if ((info & 0xFFu) == 2u) {
            if (cls <= 1u) out_abi.uses_resource_heap = true;
            if (cls == 3u) out_abi.uses_sampler_heap = true;
            continue;
        }
        if ((info & 0xFFu) != 1u || cls > 2u || kind == 0u) continue;
        const std::uint32_t rclass = cls == 0u ? 0x300u : (cls == 1u ? 0x303u : 0x302u);
        for (auto& tb : out_abi.table_bindings) {
            if (tb.rsrc_class != rclass || tb.shader_register != reg || tb.psv_res_kind != 0u) continue;
            tb.psv_res_kind = kind;
            tb.psv_res_type = PsvTypeForKind(rclass, kind, tb.psv_res_type);
        }
    }
    out_abi.has_spilled_user_data = DetectSpilledUserData(out_abi);
    return true;
}

bool DecodeGfx10VSharp(const std::uint32_t words[4], DecodedGfx10BufferDesc& out) noexcept {
    out = DecodedGfx10BufferDesc{};
    if (!words) return false;

    // SQ_BUF_RSRC_WORD3[31:30] == 0 fuer V# (im Gegensatz zu T#, wo Bit 31 == 1 ist)
    if ((words[3] & 0x80000000u) != 0u) return false;

    const std::uint64_t va = static_cast<std::uint64_t>(words[0]) |
                             (static_cast<std::uint64_t>(words[1] & 0xFFFFu) << 32);
    if (va < 0x10000ULL) return false;

    const std::uint32_t stride = (words[1] >> 16) & 0x3FFFu;
    const std::uint32_t num_rec = words[2];
    const std::uint32_t dfmt = (words[3] >> 12) & 0xFu;
    const std::uint32_t nfmt = (words[3] >> 16) & 0x7u;
    const std::uint32_t oob = (words[3] >> 28) & 0x3u;
    if (num_rec == 0u) return false;

    out.gpu_va = va;
    out.stride = stride;
    out.num_records = num_rec;
    out.shader_4_component_mapping = DecodeComponentMapping(words[3]);

    out.srv_desc.Shader4ComponentMapping = out.shader_4_component_mapping;
    out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;

    if (stride > 0u) {
        out.is_structured = true;
        out.format = DXGI_FORMAT_UNKNOWN;
        out.byte_size = (oob == 2u) ? static_cast<std::uint64_t>(num_rec)
                                    : static_cast<std::uint64_t>(num_rec) * stride;
        const UINT elems = static_cast<UINT>((std::max<std::uint64_t>)(1ULL, out.byte_size / stride));
        out.srv_desc.Format = DXGI_FORMAT_UNKNOWN;
        out.srv_desc.Buffer.StructureByteStride = stride;
        out.srv_desc.Buffer.NumElements = elems;
        out.uav_desc.Format = DXGI_FORMAT_UNKNOWN;
        out.uav_desc.Buffer.StructureByteStride = stride;
        out.uav_desc.Buffer.NumElements = elems;
    } else if (oob == 2u || dfmt == 0u) {
        out.is_raw = true;
        out.format = DXGI_FORMAT_R32_TYPELESS;
        out.byte_size = static_cast<std::uint64_t>(num_rec);
        const UINT dwords = static_cast<UINT>((std::max<std::uint64_t>)(1ULL, (out.byte_size + 3ULL) / 4ULL));
        out.srv_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        out.srv_desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        out.srv_desc.Buffer.NumElements = dwords;
        out.uav_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        out.uav_desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        out.uav_desc.Buffer.NumElements = dwords;
    } else {
        out.is_typed = true;
        out.format = DecodeGfx10BufFormat(dfmt, nfmt);
        if (out.format == DXGI_FORMAT_UNKNOWN) out.format = DXGI_FORMAT_R32_UINT;
        const std::uint32_t bpe = xsx::LinearFormatElementBytes(out.format);
        if (!bpe) return false;
        out.byte_size = static_cast<std::uint64_t>(num_rec);
        const UINT elems = static_cast<UINT>((std::max<std::uint64_t>)(1ULL, out.byte_size / bpe));
        out.srv_desc.Format = out.format;
        out.srv_desc.Buffer.NumElements = elems;
        out.uav_desc.Format = out.format;
        out.uav_desc.Buffer.NumElements = elems;
    }
    return true;
}

bool DecodeGfx10TSharp(const std::uint32_t words[8], DecodedGfx10ImageDesc& out) noexcept {
    out = DecodedGfx10ImageDesc{};
    if (!words) return false;

    const std::uint32_t rsrc_type = (words[3] >> 28) & 0xFu;
    if (rsrc_type < 8u) return false; // 8..15 sind gueltige SQ_RSRC_IMG_* Typen

    const std::uint64_t va = (static_cast<std::uint64_t>(words[0]) << 8) |
                             (static_cast<std::uint64_t>(words[1] & 0xFFu) << 40);
    if (va < 0x10000ULL) return false;

    const std::uint32_t img_fmt = (words[1] >> 20) & 0x1FFu;
    if (img_fmt == 0u) return false;

    const std::uint32_t width_m1 = ((words[2] & 0x3FFFu) << 2) | ((words[1] >> 30) & 0x3u);
    const std::uint32_t height_m1 = (words[2] >> 14) & 0x3FFFu;
    const std::uint32_t base_lvl = (words[3] >> 12) & 0xFu;
    const std::uint32_t last_lvl = (words[3] >> 16) & 0xFu;
    const std::uint32_t sw_mode = (words[3] >> 20) & 0x1Fu;
    const std::uint32_t depth_field = words[4] & 0x1FFFu;
    const std::uint32_t base_arr = (words[4] >> 16) & 0x1FFFu;
    const std::uint32_t max_mip_field = (words[5] >> 4) & 0xFu;
    const bool comp_en = ((words[6] >> 21) & 0x1u) != 0u;
    const float min_lod = static_cast<float>((words[1] >> 8) & 0xFFFu) / 256.0f;

    const bool is_64k_sw = (sw_mode >= 8u && sw_mode <= 11u) || (sw_mode >= 16u && sw_mode <= 19u) ||
                           (sw_mode >= 24u && sw_mode <= 27u);
    const bool is_4k_sw = (sw_mode >= 4u && sw_mode <= 7u) || (sw_mode >= 20u && sw_mode <= 23u);
    std::uint64_t clean_va = va;
    std::uint8_t pb_xor = 0u;
    if (is_64k_sw) {
        clean_va = va & ~0xFFFFULL;
        if (sw_mode >= 24u && sw_mode <= 27u) {
            pb_xor = static_cast<std::uint8_t>((va >> 8) & 0xFFu);
        }
    } else if (is_4k_sw) {
        clean_va = va & ~0xFFFULL;
        if (sw_mode >= 20u && sw_mode <= 23u) {
            pb_xor = static_cast<std::uint8_t>((va >> 8) & 0x0Fu);
        }
    }
    if (clean_va < 0x10000ULL) return false;

    out.raw_va = va;
    out.image_base_va = clean_va;
    out.gpu_va = clean_va;
    out.width = width_m1 + 1u;
    out.height = height_m1 + 1u;
    out.base_level = base_lvl;
    out.swizzle_mode = sw_mode;
    out.pipe_bank_xor = pb_xor;
    out.max_mip = static_cast<std::uint8_t>(max_mip_field);
    out.compression_en = comp_en;
    out.format = DecodeGfx10ImgFormat(img_fmt);
    out.shader_4_component_mapping = DecodeComponentMapping(words[3]);

    if (rsrc_type == 14u || rsrc_type == 15u) {
        out.mip_levels = 1u;
        out.sample_count = 1u << (std::min)(4u, last_lvl);
        out.total_resource_mips = 1u;
    } else {
        out.mip_levels = (last_lvl >= base_lvl) ? (last_lvl - base_lvl + 1u) : 1u;
        out.sample_count = 1u;
        const std::uint32_t view_end = base_lvl + out.mip_levels;
        out.total_resource_mips = static_cast<std::uint8_t>(
            (std::min)(16u, (std::max)(max_mip_field + 1u, view_end)));
    }

    out.srv_desc.Format = out.format;
    out.srv_desc.Shader4ComponentMapping = out.shader_4_component_mapping;
    out.uav_desc.Format = out.format;

    switch (rsrc_type) {
        case 8u: // 1D
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            out.srv_desc.Texture1D.MostDetailedMip = out.base_level;
            out.srv_desc.Texture1D.MipLevels = out.mip_levels;
            out.srv_desc.Texture1D.ResourceMinLODClamp = min_lod;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
            out.uav_desc.Texture1D.MipSlice = out.base_level;
            break;
        case 12u: // 1D_ARRAY
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE1D;
            out.first_array_slice = base_arr;
            out.array_size = (depth_field >= base_arr) ? (depth_field - base_arr + 1u) : 1u;
            out.depth_or_array = base_arr + out.array_size;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
            out.srv_desc.Texture1DArray.MostDetailedMip = out.base_level;
            out.srv_desc.Texture1DArray.MipLevels = out.mip_levels;
            out.srv_desc.Texture1DArray.FirstArraySlice = out.first_array_slice;
            out.srv_desc.Texture1DArray.ArraySize = out.array_size;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
            out.uav_desc.Texture1DArray.MipSlice = out.base_level;
            out.uav_desc.Texture1DArray.FirstArraySlice = out.first_array_slice;
            out.uav_desc.Texture1DArray.ArraySize = out.array_size;
            break;
        case 10u: // 3D
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
            out.depth_or_array = depth_field + 1u;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            out.srv_desc.Texture3D.MostDetailedMip = out.base_level;
            out.srv_desc.Texture3D.MipLevels = out.mip_levels;
            out.srv_desc.Texture3D.ResourceMinLODClamp = min_lod;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
            out.uav_desc.Texture3D.MipSlice = out.base_level;
            out.uav_desc.Texture3D.WSize = out.depth_or_array;
            break;
        case 11u: { // CUBE / CUBE_ARRAY
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            out.first_array_slice = base_arr;
            out.array_size = (depth_field >= base_arr) ? (depth_field - base_arr + 1u) : 6u;
            out.depth_or_array = base_arr + out.array_size;
            if (out.array_size > 6u) {
                out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
                out.srv_desc.TextureCubeArray.MostDetailedMip = out.base_level;
                out.srv_desc.TextureCubeArray.MipLevels = out.mip_levels;
                out.srv_desc.TextureCubeArray.First2DArrayFace = out.first_array_slice;
                out.srv_desc.TextureCubeArray.NumCubes = out.array_size / 6u;
            } else {
                out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                out.srv_desc.TextureCube.MostDetailedMip = out.base_level;
                out.srv_desc.TextureCube.MipLevels = out.mip_levels;
                out.srv_desc.TextureCube.ResourceMinLODClamp = min_lod;
            }
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            out.uav_desc.Texture2DArray.MipSlice = out.base_level;
            out.uav_desc.Texture2DArray.FirstArraySlice = out.first_array_slice;
            out.uav_desc.Texture2DArray.ArraySize = out.array_size;
            break;
        }
        case 13u: // 2D_ARRAY
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            out.first_array_slice = base_arr;
            out.array_size = (depth_field >= base_arr) ? (depth_field - base_arr + 1u) : 1u;
            out.depth_or_array = base_arr + out.array_size;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            out.srv_desc.Texture2DArray.MostDetailedMip = out.base_level;
            out.srv_desc.Texture2DArray.MipLevels = out.mip_levels;
            out.srv_desc.Texture2DArray.FirstArraySlice = out.first_array_slice;
            out.srv_desc.Texture2DArray.ArraySize = out.array_size;
            out.srv_desc.Texture2DArray.ResourceMinLODClamp = min_lod;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            out.uav_desc.Texture2DArray.MipSlice = out.base_level;
            out.uav_desc.Texture2DArray.FirstArraySlice = out.first_array_slice;
            out.uav_desc.Texture2DArray.ArraySize = out.array_size;
            break;
        case 14u: // 2D_MSAA
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            break;
        case 15u: // 2D_MSAA_ARRAY
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            out.first_array_slice = base_arr;
            out.array_size = (depth_field >= base_arr) ? (depth_field - base_arr + 1u) : 1u;
            out.depth_or_array = base_arr + out.array_size;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
            out.srv_desc.Texture2DMSArray.FirstArraySlice = out.first_array_slice;
            out.srv_desc.Texture2DMSArray.ArraySize = out.array_size;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            break;
        default: // 9 = 2D
            out.resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            out.srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            out.srv_desc.Texture2D.MostDetailedMip = out.base_level;
            out.srv_desc.Texture2D.MipLevels = out.mip_levels;
            out.srv_desc.Texture2D.ResourceMinLODClamp = min_lod;
            out.uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            out.uav_desc.Texture2D.MipSlice = out.base_level;
            break;
    }
    return true;
}

bool DecodeGfx10SSharp(const std::uint32_t words[4], DecodedGfx10SamplerDesc& out) noexcept {
    out = DecodedGfx10SamplerDesc{};
    if (!words) return false;
    if (words[0] == 0u && words[1] == 0u && words[2] == 0u && words[3] == 0u) return false;

    out.sampler_desc.AddressU = DecodeGfx10ClampMode((words[0] >> 0) & 0x7u);
    out.sampler_desc.AddressV = DecodeGfx10ClampMode((words[0] >> 3) & 0x7u);
    out.sampler_desc.AddressW = DecodeGfx10ClampMode((words[0] >> 6) & 0x7u);

    const std::uint32_t aniso_pow = (words[0] >> 9) & 0x7u;
    out.sampler_desc.MaxAnisotropy = (std::min)(16u, 1u << (std::min)(4u, aniso_pow));
    const std::uint32_t cmp_fn = (words[0] >> 12) & 0x7u;
    const bool cmp_en = ((words[0] >> 20) & 0x1u) != 0u;
    out.sampler_desc.ComparisonFunc = cmp_en
                                          ? static_cast<D3D12_COMPARISON_FUNC>(cmp_fn + 1u)
                                          : D3D12_COMPARISON_FUNC_NEVER;
    out.force_unnormalized = ((words[0] >> 15) & 0x1u) != 0u;

    out.sampler_desc.MinLOD = static_cast<float>(words[1] & 0xFFFu) / 256.0f;
    out.sampler_desc.MaxLOD = static_cast<float>((words[1] >> 12) & 0xFFFu) / 256.0f;
    if (out.sampler_desc.MaxLOD < out.sampler_desc.MinLOD) {
        out.sampler_desc.MaxLOD = D3D12_FLOAT32_MAX;
    }

    const std::int32_t raw_bias = static_cast<std::int32_t>(words[2] & 0x3FFFu);
    const std::int32_t signed_bias = (raw_bias & 0x2000) ? (raw_bias - 0x4000) : raw_bias;
    out.sampler_desc.MipLODBias = static_cast<float>(signed_bias) / 256.0f;

    const std::uint32_t mag_f = (words[2] >> 20) & 0x3u;
    const std::uint32_t min_f = (words[2] >> 22) & 0x3u;
    const std::uint32_t mip_f = (words[2] >> 26) & 0x3u;

    if (mag_f >= 2u || min_f >= 2u) {
        out.sampler_desc.Filter = cmp_en ? D3D12_FILTER_COMPARISON_ANISOTROPIC : D3D12_FILTER_ANISOTROPIC;
    } else {
        const D3D12_FILTER_TYPE f_min = (min_f != 0u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE f_mag = (mag_f != 0u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_TYPE f_mip = (mip_f == 2u) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
        const D3D12_FILTER_REDUCTION_TYPE red =
            cmp_en ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        out.sampler_desc.Filter = D3D12_ENCODE_BASIC_FILTER(f_min, f_mag, f_mip, red);
    }

    const std::uint32_t bcol = (words[3] >> 30) & 0x3u;
    if (bcol == 2u) {
        out.sampler_desc.BorderColor[0] = 1.0f;
        out.sampler_desc.BorderColor[1] = 1.0f;
        out.sampler_desc.BorderColor[2] = 1.0f;
        out.sampler_desc.BorderColor[3] = 1.0f;
    } else if (bcol == 1u) {
        out.sampler_desc.BorderColor[3] = 1.0f;
    }
    return true;
}

void EncodeGfx10VSharp(std::uint64_t gpu_va,
                       std::uint32_t stride,
                       std::uint32_t num_records,
                       DXGI_FORMAT typed_format,
                       bool is_raw,
                       std::uint32_t out_words[4]) noexcept {
    if (!out_words) return;
    out_words[0] = static_cast<std::uint32_t>(gpu_va & 0xFFFFFFFFULL);
    out_words[1] = static_cast<std::uint32_t>((gpu_va >> 32) & 0xFFFFULL) | ((stride & 0x3FFFu) << 16);
    out_words[2] = num_records;
    std::uint32_t dfmt = 0u, nfmt = 0u;
    if (!is_raw && stride == 0u) {
        EncodeGfx10BufFormat(typed_format, dfmt, nfmt);
    }
    const std::uint32_t dst_sel = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9); // RGBA
    const std::uint32_t oob = is_raw ? 2u : 0u;
    out_words[3] = dst_sel | ((dfmt & 0xFu) << 12) | ((nfmt & 0x7u) << 16) | (oob << 28);
}

void EncodeGfx10TSharp2D(std::uint64_t gpu_va,
                         std::uint32_t width,
                         std::uint32_t height,
                         std::uint32_t array_slices,
                         std::uint32_t base_mip,
                         std::uint32_t mip_levels,
                         DXGI_FORMAT format,
                         std::uint32_t swizzle_mode,
                         bool is_cube,
                         std::uint32_t out_words[8],
                         std::uint8_t pipe_bank_xor,
                         std::uint32_t total_resource_mips) noexcept {
    if (!out_words) return;
    std::memset(out_words, 0, sizeof(std::uint32_t) * 8u);
    const std::uint32_t w_m1 = (std::max)(1u, width) - 1u;
    const std::uint32_t h_m1 = (std::max)(1u, height) - 1u;
    const std::uint32_t last_mip = base_mip + (std::max)(1u, mip_levels) - 1u;
    const std::uint32_t max_mip = (total_resource_mips > 0u)
                                      ? ((std::max)(total_resource_mips - 1u, last_mip))
                                      : last_mip;
    const std::uint32_t img_fmt = EncodeGfx10ImgFormat(format);
    const std::uint32_t dst_sel = (4u << 0) | (5u << 3) | (6u << 6) | (7u << 9);
    const std::uint32_t rtype = is_cube ? 11u : ((array_slices > 1u) ? 13u : 9u);

    std::uint32_t xor_low = 0u;
    if (swizzle_mode >= 24u && swizzle_mode <= 27u) {
        xor_low = static_cast<std::uint32_t>(pipe_bank_xor);
    } else if (swizzle_mode >= 20u && swizzle_mode <= 23u) {
        xor_low = static_cast<std::uint32_t>(pipe_bank_xor & 0x0Fu);
    }

    out_words[0] = static_cast<std::uint32_t>((gpu_va >> 8) & 0xFFFFFFFFULL) | xor_low;
    out_words[1] = static_cast<std::uint32_t>((gpu_va >> 40) & 0xFFULL) |
                   ((img_fmt & 0x1FFu) << 20) |
                   ((w_m1 & 0x3u) << 30);
    out_words[2] = ((w_m1 >> 2) & 0x3FFFu) | ((h_m1 & 0x3FFFu) << 14);
    out_words[3] = dst_sel |
                   ((base_mip & 0xFu) << 12) |
                   ((last_mip & 0xFu) << 16) |
                   ((swizzle_mode & 0x1Fu) << 20) |
                   (rtype << 28);
    out_words[4] = ((std::max)(1u, array_slices) - 1u) & 0x1FFFu;
    out_words[5] = (max_mip & 0xFu) << 4;
}

void EncodeGfx10SSharp(const D3D12_SAMPLER_DESC& desc, std::uint32_t out_words[4]) noexcept {
    if (!out_words) return;
    std::memset(out_words, 0, sizeof(std::uint32_t) * 4u);
    std::uint32_t aniso_pow = 0u;
    for (UINT a = (std::max)(1u, desc.MaxAnisotropy); a > 1u && aniso_pow < 4u; a >>= 1u) {
        ++aniso_pow;
    }
    const bool cmp_en = D3D12_DECODE_FILTER_REDUCTION(desc.Filter) == D3D12_FILTER_REDUCTION_TYPE_COMPARISON;
    const std::uint32_t cmp_fn = (desc.ComparisonFunc >= D3D12_COMPARISON_FUNC_NEVER &&
                                  desc.ComparisonFunc <= D3D12_COMPARISON_FUNC_ALWAYS)
                                     ? (static_cast<std::uint32_t>(desc.ComparisonFunc) - 1u)
                                     : 0u;
    out_words[0] = (EncodeGfx10ClampMode(desc.AddressU) << 0) |
                   (EncodeGfx10ClampMode(desc.AddressV) << 3) |
                   (EncodeGfx10ClampMode(desc.AddressW) << 6) |
                   (aniso_pow << 9) |
                   (cmp_fn << 12) |
                   (cmp_en ? (1u << 20) : 0u);

    const auto clamp_lod = [](float v) -> std::uint32_t {
        if (v <= 0.0f) return 0u;
        if (v >= 15.996f) return 0xFFFu;
        return static_cast<std::uint32_t>(std::lround(v * 256.0f)) & 0xFFFu;
    };
    out_words[1] = clamp_lod(desc.MinLOD) | (clamp_lod(desc.MaxLOD) << 12);

    const std::int32_t bias_fp = (std::max)(-8192, (std::min)(8191, static_cast<std::int32_t>(std::lround(desc.MipLODBias * 256.0f))));
    const bool is_aniso = D3D12_DECODE_IS_ANISOTROPIC_FILTER(desc.Filter);
    const std::uint32_t mag_f = is_aniso ? 2u : ((D3D12_DECODE_MAG_FILTER(desc.Filter) == D3D12_FILTER_TYPE_LINEAR) ? 1u : 0u);
    const std::uint32_t min_f = is_aniso ? 2u : ((D3D12_DECODE_MIN_FILTER(desc.Filter) == D3D12_FILTER_TYPE_LINEAR) ? 1u : 0u);
    const std::uint32_t mip_f = (D3D12_DECODE_MIP_FILTER(desc.Filter) == D3D12_FILTER_TYPE_LINEAR) ? 2u : 1u;
    out_words[2] = (static_cast<std::uint32_t>(bias_fp) & 0x3FFFu) |
                   (mag_f << 20) |
                   (min_f << 22) |
                   (mip_f << 26);

    if (desc.BorderColor[0] > 0.5f && desc.BorderColor[3] > 0.5f) {
        out_words[3] = (2u << 30);
    } else if (desc.BorderColor[3] > 0.5f) {
        out_words[3] = (1u << 30);
    }
}

} // namespace xsx::shader
