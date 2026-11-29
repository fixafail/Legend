#include "shader_graphics_golden_tests.h"
#include "test_title_buffer.h"
#include "test_root_signature.h"

#include "shader/dxbc_container.h"
#include "shader/dxc_compiler.h"
#include "common/telemetry.h"
#include "shader/rdna2_decoder.h"
#include "shader/shader_recompiler.h"
#include "shims/d3d12_xs/d3d12_pipeline_stages.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "quad_mask_test_support.h"

#include <d3d12.h>
#include <windows.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" HRESULT WINAPI D3D12XboxCreateDevice(
    void*, const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**);

namespace xsx::shader {

namespace {

template <typename T>
T VtblCall(void* obj, std::size_t byte_off) {
    auto** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vtbl[byte_off / sizeof(void*)]);
}

template <typename Inner, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
struct alignas(void*) StreamSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Inner inner{};
};

inline std::uint32_t F32Bits(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

// --- gfx10 Instruktions-Encoder fuer VS/PS Golden-Image-Programme ---
constexpr std::uint32_t EncSop1(std::uint32_t op, std::uint32_t sd, std::uint32_t s0) {
    return (0x17Du << 23) | ((sd & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSopp(std::uint32_t op, std::int16_t simm) {
    return (0x17Fu << 23) | ((op & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncSmem0(std::uint32_t op, std::uint8_t sdata, std::uint8_t sbase_even) {
    return (0x3Du << 26) | ((op & 0xFFu) << 18) | ((static_cast<std::uint32_t>(sdata) & 0x7Fu) << 6) |
           ((static_cast<std::uint32_t>(sbase_even) >> 1) & 0x3Fu);
}
constexpr std::uint32_t EncSmem1(std::uint8_t soffset, std::uint32_t imm21) {
    return ((static_cast<std::uint32_t>(soffset) & 0x7Fu) << 25) | (imm21 & 0x1FFFFFu);
}
constexpr std::uint32_t EncVop1(std::uint32_t op, std::uint32_t vd, std::uint32_t s0) {
    return (0x3Fu << 25) | ((vd & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVop2(std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) {
    return ((op & 0x3Fu) << 25) | ((vd & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVopc(std::uint32_t op, std::uint32_t vs1, std::uint32_t s0) {
    return (0x3Eu << 25) | ((op & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVintrp(std::uint32_t op, std::uint8_t vdst, std::uint8_t attr,
                                  std::uint8_t chan, std::uint8_t vsrc) {
    return (0x32u << 26) | (static_cast<std::uint32_t>(vdst) << 18) | ((op & 3u) << 16) |
           ((static_cast<std::uint32_t>(attr) & 0x3Fu) << 10) |
           ((static_cast<std::uint32_t>(chan) & 3u) << 8) | vsrc;
}
constexpr std::uint32_t EncMimg0(std::uint32_t op, std::uint8_t dmask, std::uint8_t dim = 1u, std::uint8_t nsa = 0u) {
    return (0x3Cu << 26) | ((op & 0x7Fu) << 18) | ((static_cast<std::uint32_t>(dmask) & 0xFu) << 8) |
           ((static_cast<std::uint32_t>(dim) & 7u) << 3) | ((static_cast<std::uint32_t>(nsa) & 3u) << 1);
}
constexpr std::uint32_t EncMimg1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4, std::uint8_t ssamp_div4) {
    return (static_cast<std::uint32_t>(ssamp_div4 & 0x1Fu) << 21) |
           (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}
constexpr std::uint32_t EncExp0(std::uint8_t target, std::uint8_t en, bool compr, bool done, bool vm = false) {
    return (0x3Eu << 26) | (vm ? (1u << 12) : 0u) | (done ? (1u << 11) : 0u) |
           (compr ? (1u << 10) : 0u) | ((static_cast<std::uint32_t>(target) & 0x3Fu) << 4) | (en & 0xFu);
}
constexpr std::uint32_t EncExp1(std::uint8_t v0, std::uint8_t v1, std::uint8_t v2, std::uint8_t v3) {
    return (static_cast<std::uint32_t>(v3) << 24) | (static_cast<std::uint32_t>(v2) << 16) |
           (static_cast<std::uint32_t>(v1) << 8) | v0;
}

// Komprimiert einen FSSM-Puffer in einen gueltigen RFC-1950-Stored-Deflate-Zlib-Block (ohne externe Abhaengigkeiten)
std::vector<std::uint8_t> WrapZlibStoredRfc1950(const std::vector<std::uint8_t>& raw) {
    std::vector<std::uint8_t> out;
    out.reserve(raw.size() + 16u);
    out.push_back(0x78u);
    out.push_back(0x01u); // CMF/FLG (No compression, gueltige Header-Pruefsumme: (0x78*256 + 1) % 31 == 0)

    std::size_t pos = 0u;
    while (pos < raw.size() || raw.empty()) {
        const std::size_t rem = raw.size() - pos;
        const std::uint16_t blk = static_cast<std::uint16_t>((std::min<std::size_t>)(rem, 65535u));
        const bool is_final = (pos + blk >= raw.size());
        out.push_back(is_final ? 0x01u : 0x00u);
        out.push_back(static_cast<std::uint8_t>(blk & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((blk >> 8) & 0xFFu));
        const std::uint16_t nlen = static_cast<std::uint16_t>(~blk);
        out.push_back(static_cast<std::uint8_t>(nlen & 0xFFu));
        out.push_back(static_cast<std::uint8_t>((nlen >> 8) & 0xFFu));
        out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                   raw.begin() + static_cast<std::ptrdiff_t>(pos + blk));
        pos += blk;
        if (raw.empty()) break;
    }

    // Adler-32 (Big-Endian)
    std::uint32_t s1 = 1u, s2 = 0u;
    for (const std::uint8_t b : raw) {
        s1 = (s1 + b) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    const std::uint32_t adler = (s2 << 16) | s1;
    out.push_back(static_cast<std::uint8_t>((adler >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((adler >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((adler >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(adler & 0xFFu));
    return out;
}

struct FssmBuildSpec {
    ShaderStage stage = ShaderStage::Pixel;
    std::vector<SignatureElement> inputs;
    std::vector<SignatureElement> outputs;
    std::vector<PsvResourceBinding> resources;
    std::vector<std::uint8_t> ps_attr_to_isg_reg;
    std::vector<std::uint8_t> export_to_osg_reg;
    std::uint32_t packed_rows = 0;
    std::uint32_t spi_ps_input_addr = 0x0302u;
    std::vector<ScarlettTableBinding> table_bindings;
    std::vector<std::uint32_t> isa_words;
};

std::vector<std::uint8_t> BuildScarlettFssmDxbc(const FssmBuildSpec& spec) {
    auto put_u32 = [](std::vector<std::uint8_t>& buf, std::size_t off, std::uint32_t v) {
        std::memcpy(buf.data() + off, &v, 4u);
    };
    auto put_u64 = [](std::vector<std::uint8_t>& buf, std::size_t off, std::uint64_t v) {
        std::memcpy(buf.data() + off, &v, 8u);
    };
    auto append_u32 = [](std::vector<std::uint8_t>& buf, std::uint32_t v) {
        const std::size_t p = buf.size();
        buf.resize(p + 4u);
        std::memcpy(buf.data() + p, &v, 4u);
    };

    // 1. FSSM-Modul konstruieren (StageHeader bei sh = 0xB0, PS attr table bei sh+0x88, SPI_PS_INPUT_ADDR bei sh+0x198)
    const std::size_t sh = 0xB0u;
    const std::size_t code_abs = 0x300u;
    const std::size_t code_dwords = 6u + spec.isa_words.size();
    const std::size_t code_sz = code_dwords * 4u;
    const std::size_t rsrc_abs = code_abs + code_sz;
    const std::size_t rsrc_sz = spec.table_bindings.size() * 20u;
    const std::size_t fssm_total = rsrc_abs + rsrc_sz + 32u;

    std::vector<std::uint8_t> fssm(fssm_total, 0u);
    std::memcpy(fssm.data(), "FSSM", 4u);
    put_u32(fssm, 0x04u, 0x101u);
    put_u32(fssm, 0x08u, static_cast<std::uint32_t>(fssm_total));
    const std::size_t stage_slot = spec.stage == ShaderStage::Pixel ? 5u : spec.stage == ShaderStage::Mesh ? 8u : 4u;
    for (std::size_t s = 0u; s < 12u; ++s) {
        put_u64(fssm, 0x18u + s * 8u, (s == stage_slot) ? sh : 0xDEADBEEFDEADBEEFULL);
    }
    put_u64(fssm, sh + 0x10u, code_abs - 0x10u);
    put_u64(fssm, sh + 0x18u, code_sz);
    put_u64(fssm, sh + 0x38u, 0xDEADBEEFDEADBEEFULL); // meta_off
    put_u64(fssm, sh + 0x40u, spec.table_bindings.empty() ? 0xDEADBEEFDEADBEEFULL : (rsrc_abs - 0x10u));
    put_u32(fssm, sh + 0x48u, 0u);
    put_u32(fssm, sh + 0x4Cu, static_cast<std::uint32_t>(spec.table_bindings.size()));
    put_u64(fssm, sh + 0x70u, 0xDEADBEEFDEADBEEFULL);

    if (spec.stage == ShaderStage::Pixel) {
        put_u32(fssm, sh + 0x188u, static_cast<std::uint32_t>(spec.ps_attr_to_isg_reg.size()));
        put_u32(fssm, sh + 0x194u, 0x0003u);
        put_u32(fssm, sh + 0x198u, spec.spi_ps_input_addr);
        for (std::size_t a = 0u; a < spec.ps_attr_to_isg_reg.size(); ++a) {
            const std::uint32_t entry_w0 = (0x0Fu << 16) | (static_cast<std::uint32_t>(spec.ps_attr_to_isg_reg[a]) << 8) | 0x06u;
            put_u32(fssm, sh + 0x88u + a * 8u, entry_w0);
            const auto row = spec.ps_attr_to_isg_reg[a];
            const bool packed = (spec.packed_rows & (1u << row)) != 0;
            put_u32(fssm, sh + 0x8Cu + a * 8u, (packed ? 0x1A000000u : 0x02000000u) | (static_cast<std::uint32_t>(row) << 16));
        }
    } else {
        put_u32(fssm, sh + 0x1ECu, static_cast<std::uint32_t>(spec.export_to_osg_reg.size()));
        for (std::size_t i = 0; i < spec.export_to_osg_reg.size(); ++i) {
            auto* record = fssm.data() + sh + 0x12Cu + 6u * i;
            const auto row = spec.export_to_osg_reg[i];
            record[0] = 6;
            record[1] = row;
            record[2] = static_cast<BYTE>(i);
            if (spec.packed_rows & (1u << row)) { record[3] = row; record[5] = 3; }
        }
    }

    // 6-Dword Scarlett Hash-Praeambel + ISA
    put_u32(fssm, code_abs + 0u, 0xD5801234u);
    put_u32(fssm, code_abs + 4u, 0x03FE0001u);
    put_u32(fssm, code_abs + 8u, 0xCAFEBABEu);
    put_u32(fssm, code_abs + 12u, 0xD5805678u);
    put_u32(fssm, code_abs + 16u, 0x03FF0002u);
    put_u32(fssm, code_abs + 20u, 0x12345678u);
    for (std::size_t i = 0u; i < spec.isa_words.size(); ++i) {
        put_u32(fssm, code_abs + 24u + i * 4u, spec.isa_words[i]);
    }

    // RSRC-Tabelle schreiben
    for (std::size_t r = 0u; r < spec.table_bindings.size(); ++r) {
        const auto& tb = spec.table_bindings[r];
        const std::size_t ro = rsrc_abs + r * 20u;
        put_u32(fssm, ro + 0u, tb.rsrc_class);
        put_u32(fssm, ro + 4u, tb.table_dword_offset);
        put_u32(fssm, ro + 8u, tb.shader_register);
        put_u32(fssm, ro + 12u, tb.stride_or_dim);
        const std::uint32_t packed = ((tb.root_param_index & 0xFFFFu) << 16) |
                                     ((tb.table_ptr_sgpr & 0xFFu) << 8) |
                                     (tb.descriptor_dwords & 0xFFu);
        put_u32(fssm, ro + 16u, packed);
    }

    const auto zfssm = WrapZlibStoredRfc1950(fssm);

    // 2. ISG1 / OSG1 Chunks
    auto make_sig_chunk = [&](const char* tag, const std::vector<SignatureElement>& elems) {
        std::vector<std::uint8_t> body;
        append_u32(body, static_cast<std::uint32_t>(elems.size()));
        append_u32(body, 8u);
        const std::size_t str_base = 8u + elems.size() * 32u;
        std::vector<std::uint32_t> noffs(elems.size());
        std::vector<std::uint8_t> strtab;
        for (std::size_t i = 0u; i < elems.size(); ++i) {
            noffs[i] = static_cast<std::uint32_t>(str_base + strtab.size());
            strtab.insert(strtab.end(), elems[i].semantic_name.begin(), elems[i].semantic_name.end());
            strtab.push_back(0u);
        }
        for (std::size_t i = 0u; i < elems.size(); ++i) {
            append_u32(body, elems[i].stream);
            append_u32(body, noffs[i]);
            append_u32(body, elems[i].semantic_index);
            append_u32(body, elems[i].system_value);
            append_u32(body, elems[i].component_type);
            append_u32(body, elems[i].register_index);
            const std::uint32_t masks = static_cast<std::uint32_t>(elems[i].mask) |
                                        (static_cast<std::uint32_t>(elems[i].rw_mask) << 8);
            append_u32(body, masks);
            append_u32(body, 0u);
        }
        while ((strtab.size() & 3u) != 0u) strtab.push_back(0u);
        body.insert(body.end(), strtab.begin(), strtab.end());

        std::vector<std::uint8_t> ch(8u + body.size());
        std::memcpy(ch.data(), tag, 4u);
        put_u32(ch, 4u, static_cast<std::uint32_t>(body.size()));
        std::memcpy(ch.data() + 8u, body.data(), body.size());
        return ch;
    };

    // 3. PSV0 Chunk inkl. Ressourcen UND PSVSignatureElement0 (InterpolationMode bei +13)
    std::vector<std::uint8_t> psv_ch;
    {
        std::vector<std::uint8_t> body;
        const std::uint32_t info_sz = 0x34u;
        body.resize(4u + info_sz, 0u);
        put_u32(body, 0u, info_sz);
        body[4u + 24u] = spec.stage == ShaderStage::Mesh ? 13u : static_cast<std::uint8_t>(spec.stage);
        if (spec.stage == ShaderStage::Mesh) {
            put_u32(body, 4u + 12u, (1u << 16) | 3u);
            body[4u + 27u] = 2u;  // triangles
            put_u32(body, 4u + 36u, 64u);
            put_u32(body, 4u + 40u, 1u);
            put_u32(body, 4u + 44u, 1u);
        }
        body[4u + 0x1Cu] = static_cast<std::uint8_t>(spec.inputs.size());
        body[4u + 0x1Du] = static_cast<std::uint8_t>(spec.outputs.size());

        append_u32(body, static_cast<std::uint32_t>(spec.resources.size()));
        if (!spec.resources.empty()) {
            append_u32(body, 24u);
            for (const auto& r : spec.resources) {
                append_u32(body, r.res_type);
                append_u32(body, r.space);
                append_u32(body, r.lower_bound);
                append_u32(body, r.upper_bound);
                append_u32(body, r.res_kind);
                append_u32(body, r.res_flags);
            }
        }
        append_u32(body, 4u); // StringTable size = 4
        append_u32(body, 0u); // "\0\0\0\0"
        append_u32(body, 1u); // SemanticIndexTable count = 1
        append_u32(body, 0u);
        if (!spec.inputs.empty() || !spec.outputs.empty()) {
            append_u32(body, 16u); // sizeof(PSVSignatureElement0)
            for (const auto& in_el : spec.inputs) {
                std::uint8_t se[16]{};
                se[8] = 1u;
                se[11] = (in_el.system_value == 1u) ? 3u : 0u;
                se[12] = static_cast<std::uint8_t>(in_el.component_type);
                se[13] = in_el.interp_mode;
                body.insert(body.end(), se, se + 16u);
            }
            for (const auto& out_el : spec.outputs) {
                std::uint8_t se[16]{};
                se[8] = 1u;
                se[12] = static_cast<std::uint8_t>(out_el.component_type);
                body.insert(body.end(), se, se + 16u);
            }
        }
        psv_ch.resize(8u + body.size());
        std::memcpy(psv_ch.data(), "PSV0", 4u);
        put_u32(psv_ch, 4u, static_cast<std::uint32_t>(body.size()));
        std::memcpy(psv_ch.data() + 8u, body.data(), body.size());
    }

    // 4. DXIL -> XDAT -> XBCH(Zlib FSSM) Chunk
    std::vector<std::uint8_t> dxil_ch;
    {
        std::vector<std::uint8_t> xbch(24u + zfssm.size(), 0u);
        std::memcpy(xbch.data(), "XBCH", 4u);
        put_u64(xbch, 8u, zfssm.size());
        put_u64(xbch, 16u, fssm.size());
        std::memcpy(xbch.data() + 24u, zfssm.data(), zfssm.size());
        while ((xbch.size() & 3u) != 0u) xbch.push_back(0u);

        // DxilProgramHeader (24 B) + XDAT (24 B Header + Entry) + XBCH
        std::vector<std::uint8_t> body(24u + 24u + xbch.size(), 0u);
        std::memcpy(body.data() + 8u, "DXIL", 4u);
        put_u32(body, 20u, 16u); // bc_off = 16 -> body + 24 ("XDAT")
        std::memcpy(body.data() + 24u, "XDAT", 4u);
        put_u32(body, 28u, 1u);                        // entry_count = 1
        put_u32(body, 36u, 0x0Du);                     // type = 0x0D (XBCH)
        put_u32(body, 40u, 48u);                       // off relativ zu dxil_chunk = 48
        put_u32(body, 44u, static_cast<std::uint32_t>(xbch.size()));
        std::memcpy(body.data() + 48u, xbch.data(), xbch.size());
        put_u32(body, 4u, static_cast<std::uint32_t>(body.size() / 4u));

        dxil_ch.resize(8u + body.size());
        std::memcpy(dxil_ch.data(), "DXIL", 4u);
        put_u32(dxil_ch, 4u, static_cast<std::uint32_t>(body.size()));
        std::memcpy(dxil_ch.data() + 8u, body.data(), body.size());
    }

    const auto isg_ch = make_sig_chunk("ISG1", spec.inputs);
    const auto osg_ch = make_sig_chunk("OSG1", spec.outputs);

    std::vector<std::uint8_t> dxbc(32u + 4u * 4u, 0u);
    std::memcpy(dxbc.data(), "DXBC", 4u);
    put_u32(dxbc, 20u, 1u);
    put_u32(dxbc, 28u, 4u);
    const std::vector<std::uint8_t>* chunks[4] = {&isg_ch, &osg_ch, &psv_ch, &dxil_ch};
    for (int i = 0; i < 4; ++i) {
        put_u32(dxbc, 32u + static_cast<std::size_t>(i) * 4u, static_cast<std::uint32_t>(dxbc.size()));
        dxbc.insert(dxbc.end(), chunks[i]->begin(), chunks[i]->end());
    }
    put_u32(dxbc, 24u, static_cast<std::uint32_t>(dxbc.size()));
    return dxbc;
}

std::uint8_t QuantizeUnorm8ThroughFp16Rtz(float v) noexcept {
    // v_cvt_pkrtz_f16_f32 rundet Richtung Null auf FP16, danach f16->f32->UNORM8
    const float cl = (std::max)(0.0f, (std::min)(1.0f, v));
    std::uint32_t bits = F32Bits(cl);
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const std::int32_t exp = static_cast<std::int32_t>((bits >> 23) & 0xFFu) - 127 + 15;
    std::uint16_t h = 0u;
    if (exp <= 0) {
        if (exp >= -10) {
            const std::uint32_t mant = (bits & 0x7FFFFFu) | 0x800000u;
            h = static_cast<std::uint16_t>(sign | (mant >> (14 - exp)));
        }
    } else if (exp >= 31) {
        h = static_cast<std::uint16_t>(sign | 0x7BFFu);
    } else {
        h = static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exp) << 10) | ((bits & 0x7FFFFFu) >> 13));
    }
    // Zurueck nach float32
    float f16_as_f32 = 0.0f;
    const std::uint32_t he = (h >> 10) & 0x1Fu;
    const std::uint32_t hm = h & 0x3FFu;
    if (he == 0u) {
        f16_as_f32 = std::ldexp(static_cast<float>(hm), -24);
    } else {
        const std::uint32_t fb = ((static_cast<std::uint32_t>(h & 0x8000u) << 16)) |
                                 ((he + 112u) << 23) | (hm << 13);
        std::memcpy(&f16_as_f32, &fb, 4u);
    }
    return static_cast<std::uint8_t>(std::lround(f16_as_f32 * 255.0f));
}

bool TestInactivePixelInputPacking() {
    // A short, unused flat input shares a row with COLOR0, displacing the live
    // SV_Position when an upstream shader exports four components for TEXCOORD5.
    FssmBuildSpec ps;
    ps.inputs = {{"COLOR", 0, 0, 1, 0, 1, 0, 1}, {"TEXCOORD", 5, 0, 6, 1, 7, 0, 1},
                 {"SV_Position", 0, 1, 3, 2, 15, 3}};
    ps.outputs = {{"SV_Target", 0, 64, 3, 0}};
    ps.spi_ps_input_addr = 0x0300;
    ps.isa_words = {EncExp0(0, 15, false, true), EncExp1(0, 1, 0, 1), EncSopp(1, 0)};
    const auto guest = BuildScarlettFssmDxbc(ps);
    ShaderRecompiler compiler;
    compiler.Initialize({}, 6);
    xsx::d3d::PipelineStages stages;
    const auto source = stages.Intern(compiler, guest.data(), guest.size(), ShaderStage::Pixel, {});
    const auto base = stages.Compile(compiler, *source);
    if (!base) return false;

    const auto upstream = [](const char* width) {
        const std::string source = std::string("struct Out { nointerpolation uint tag:COLOR0; nointerpolation float") +
            width + " unused:TEXCOORD5; float4 pos:SV_Position; }; Out main(uint id:SV_VertexID) {"
            " Out v; v.tag=id; v.unused=id; v.pos=float4(id,0,0,1); return v; }";
        return CompileHlslToSignedDxil(source, "main", ShaderStage::Vertex);
    };
    const auto wide = upstream("4"), narrow = upstream("3");
    if (!wide.success || !narrow.success) return false;
    const auto link = [&](const auto& producer) {
        return stages.LinkPixelInputs(compiler, *source, base->dxil_bytecode, producer.bytecode, ShaderStage::Vertex);
    };
    const auto fixed = link(wide);
    if (!fixed || fixed->cache_key_hex == base->cache_key_hex || link(narrow) || link(wide) != fixed) return false;
    const auto signature = [](const auto& code) {
        ParsedShaderContainer parsed;
        ParseShaderContainer(code.data(), code.size(), ShaderStage::Pixel, parsed);
        return parsed.inputs;
    };
    const auto before = signature(base->dxil_bytecode), after = signature(fixed->dxil_bytecode);
    const auto position = [](const auto& inputs) {
        return std::find_if(inputs.begin(), inputs.end(), [](const auto& el) { return el.semantic_name == "SV_Position"; });
    };
    const auto old_pos = position(before), new_pos = position(after);
    if (old_pos == before.end() || new_pos == after.end() || !old_pos->rw_mask || new_pos->rw_mask != old_pos->rw_mask ||
        old_pos->register_index != 1 || new_pos->register_index != 2) return false;

    const std::uint32_t live[]{2}, inactive[]{1};
    if (compiler.Recompile(guest.data(), guest.size(), ShaderStage::Pixel, nullptr, {}, live).success ||
        compiler.Recompile(guest.data(), guest.size(), ShaderStage::Pixel, nullptr, inactive, inactive).success) return false;
    ps.ps_attr_to_isg_reg = {1};
    const auto wired = BuildScarlettFssmDxbc(ps);
    return !compiler.Recompile(wired.data(), wired.size(), ShaderStage::Pixel, nullptr, {}, inactive).success;
}

} // namespace

// OMSetSampleMaskX (DEC-193) on translated guest shaders. A 1x target receives all 16 combinations of
// enabled quad pixels. A 4x target receives the same combinations with partial per-sample lanes on a
// triangle edge; each sample must equal the unmasked reference where its lane enables it, else the clear.
bool TestQuadSampleMaskGuestPixels() {
    using RelFn = ULONG(WINAPI*)(void*);
    const auto fail = [](const char* what) {
        std::fprintf(stderr, "[FAIL] DEC-193 %s\n", what);
        return false;
    };
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device, &dev)) || !dev) return fail("device");
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    VtblCall<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    if (!diag) return fail("diagnostics");
    diag->SetAllowGameRootSignatures(true);
    ID3D12Device* nat_dev = diag->GetNativeDevice();

    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    VtblCall<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    VtblCall<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    VtblCall<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
        dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    VtblCall<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (!queue || !alloc || !cl || !fence) return fail("command objects");

    // A root signature from the title's device: it carries the quad-mask constant buffer (b998, space31).
    HMODULE d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    const auto serialize = reinterpret_cast<SerializeFn>(GetProcAddress(d3d12, "D3D12SerializeRootSignature"));
    const D3D12_ROOT_SIGNATURE_DESC rs_desc{0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ID3DBlob* rs_blob = nullptr;
    void* rs = nullptr;
    if (serialize && SUCCEEDED(serialize(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr)))
        VtblCall<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
            dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
    if (rs_blob) rs_blob->Release();
    if (!rs) return fail("root signature");

    // Guest VS: POSITION -> SV_Position. Guest PS: constant red (pixel position enabled in SPI_PS_INPUT_ADDR).
    FssmBuildSpec vs_spec{};
    vs_spec.stage = ShaderStage::Vertex;
    vs_spec.inputs = {{"POSITION", 0u, 0u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u}};
    vs_spec.outputs = {{"SV_Position", 0u, 1u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u}};
    vs_spec.isa_words = {EncSop1(0x21u, 4u, 4u), EncExp0(12u, 0xFu, false, true), EncExp1(4u, 5u, 6u, 7u), EncSopp(1u, 0)};
    FssmBuildSpec ps_spec{};
    ps_spec.stage = ShaderStage::Pixel;
    ps_spec.outputs = {{"SV_Target", 0u, 64u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u}};
    ps_spec.spi_ps_input_addr = 0x0302u;
    ps_spec.isa_words = {
        EncVop1(1u, 4u, 242u),                 // v_mov_b32 v4, 1.0
        EncVop1(1u, 5u, 128u),                 // v_mov_b32 v5, 0
        EncVop2(47u, 6u, 5u, 256u + 4u),       // v_cvt_pkrtz_f16_f32 v6, v4, v5 (R = 1, G = 0)
        EncVop2(47u, 7u, 4u, 256u + 5u),       // v_cvt_pkrtz_f16_f32 v7, v5, v4 (B = 0, A = 1)
        EncExp0(0u, 0xFu, true, true, true),   // exp mrt0 v6, v7 done compr vm
        EncExp1(6u, 7u, 0u, 0u),
        EncSopp(1u, 0),
    };
    const auto vs_dxbc = BuildScarlettFssmDxbc(vs_spec);
    const auto ps_dxbc = BuildScarlettFssmDxbc(ps_spec);

    const D3D12_INPUT_ELEMENT_DESC layout[1] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_DEPTH_STENCIL_DESC no_depth{};
    D3D12_RASTERIZER_DESC raster{};
    raster.FillMode = D3D12_FILL_MODE_SOLID;
    raster.CullMode = D3D12_CULL_MODE_NONE;
    raster.DepthClipEnable = TRUE;
    // DXGI_SAMPLE_DESC sits at offset 4; the explicit tail keeps the subobject a whole number of pointers.
    struct alignas(void*) SampleDescSubobject {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC;
        DXGI_SAMPLE_DESC inner{};
        std::uint32_t tail = 0;
    };
    struct QuadMaskStream {
        StreamSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
        StreamSubobject<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT> ia;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        StreamSubobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> raster;
        StreamSubobject<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL> ds;
        StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
        StreamSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
        SampleDescSubobject samples;
    };
    const auto make_pso = [&](UINT samples) {
        QuadMaskStream stream{};
        stream.rs.inner = static_cast<ID3D12RootSignature*>(rs);
        stream.ia.inner = {layout, 1u};
        stream.vs.inner = {vs_dxbc.data(), vs_dxbc.size()};
        stream.ps.inner = {ps_dxbc.data(), ps_dxbc.size()};
        stream.raster.inner = raster;
        stream.ds.inner = no_depth;
        stream.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        stream.rtvs.inner.NumRenderTargets = 1;
        stream.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        stream.samples.inner = {samples, 0u};
        const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
        void* pso = nullptr;
        VtblCall<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(dev, 0x2B0)(
            dev, &desc, xsx::d3d::kIidID3D12PipelineState, &pso);
        return pso;
    };
    void* pso1 = make_pso(1u);
    void* pso4 = make_pso(4u);
    if (!pso1 || !pso4) return fail("guest pipelines");

    using CreateCommittedFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                               D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    const auto make_buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_STATES state) {
        const D3D12_HEAP_PROPERTIES heap{type};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        void* res = nullptr;
        VtblCall<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, xsx::d3d::kIidID3D12Resource, &res);
        return res;
    };
    struct Target {
        void* texture = nullptr;
        void* heap = nullptr;
        std::uint64_t handle = 0;
    };
    const auto make_target = [&](UINT samples) {
        Target target;
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {samples, 0},
                                       D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        VtblCall<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               xsx::d3d::kIidID3D12Resource, &target.texture);
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        VtblCall<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &hd, xsx::d3d::kIidID3D12DescriptorHeap, &target.heap);
        if (target.texture && target.heap) {
            target.handle = VtblCall<std::uint64_t(WINAPI*)(void*)>(target.heap, 0x48)(target.heap);
            VtblCall<void(WINAPI*)(void*, void*, const void*, std::uint64_t)>(dev, 0xA0)(dev, target.texture, nullptr, target.handle);
        }
        return target;
    };
    // Vertices 0..2: a triangle over the whole target. Vertices 3..5: its lower-left half (an edge through pixels).
    const float vertices[6][4] = {{-1.0f, -1.0f, 0.5f, 1.0f}, {-1.0f, 3.0f, 0.5f, 1.0f}, {3.0f, -1.0f, 0.5f, 1.0f},
                                  {-1.0f, -1.0f, 0.5f, 1.0f}, {-1.0f, 1.0f, 0.5f, 1.0f}, {1.0f, -1.0f, 0.5f, 1.0f}};
    void* vb = make_buffer(D3D12_HEAP_TYPE_UPLOAD, sizeof(vertices), D3D12_RESOURCE_STATE_GENERIC_READ);
    void* readback = make_buffer(D3D12_HEAP_TYPE_READBACK, 16u * 2048u, D3D12_RESOURCE_STATE_COPY_DEST);
    Target rt1 = make_target(1u);
    Target rt4[17];
    for (auto& t : rt4) t = make_target(4u);
    bool fixtures = vb && readback && rt1.texture && rt1.heap;
    for (const auto& t : rt4) fixtures &= t.texture && t.heap;
    if (!fixtures) return fail("targets");
    void* mapped = nullptr;
    VtblCall<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(vb, 0x40)(vb, 0u, nullptr, &mapped);
    std::memcpy(mapped, vertices, sizeof(vertices));

    const auto begin_pass = [&](void* pso, const Target& target) {
        VtblCall<void(WINAPI*)(void*, void*)>(cl, 0x110)(cl, rs);
        VtblCall<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso);
        VtblCall<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl, 0xA0)(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, 8, 8};
        VtblCall<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl, 0xA8)(cl, 1u, &viewport);
        VtblCall<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl, 0xB0)(cl, 1u, &scissor);
        const D3D12_VERTEX_BUFFER_VIEW view{VtblCall<std::uint64_t(WINAPI*)(void*)>(vb, 0x58)(vb), sizeof(vertices), 16u};
        VtblCall<void(WINAPI*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*)>(cl, 0x180)(cl, 0u, 1u, &view);
        const D3D12_CPU_DESCRIPTOR_HANDLE handle{static_cast<SIZE_T>(target.handle)};
        VtblCall<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(cl, 0x190)(
            cl, 1u, &handle, FALSE, nullptr);
        const FLOAT black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        VtblCall<void(WINAPI*)(void*, std::uint64_t, const FLOAT*, UINT, const D3D12_RECT*)>(cl, 0x1A0)(cl, target.handle, black, 0u, nullptr);
    };
    const auto set_mask = [&](UINT64 mask) { VtblCall<void(WINAPI*)(void*, UINT64)>(cl, 0x470)(cl, mask); };
    const auto draw = [&](UINT first) { VtblCall<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl, 0x60)(cl, 3u, 1u, first, 0u); };
    const auto mask_for = [](UINT pattern, const UINT lanes[4]) {
        UINT64 mask = 0;
        for (UINT i = 0; i < 4u; ++i)
            if (pattern & (1u << i)) mask |= UINT64(lanes[i]) << (16u * i);
        return mask;
    };
    const UINT full_lanes[4] = {0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu};
    const UINT sample_lanes[4] = {0xFu, 0x5u, 0xAu, 0x3u};
    for (UINT pattern = 0; pattern < 16u; ++pattern) {
        begin_pass(pso1, rt1);
        set_mask(mask_for(pattern, full_lanes));
        draw(0u);
        D3D12_TEXTURE_COPY_LOCATION to{static_cast<ID3D12Resource*>(readback), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        to.PlacedFootprint = {UINT64(pattern) * 2048u, {DXGI_FORMAT_R8G8B8A8_UNORM, 8u, 8u, 1u, 256u}};
        D3D12_TEXTURE_COPY_LOCATION from{static_cast<ID3D12Resource*>(rt1.texture), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = 0;
        VtblCall<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*,
                               const D3D12_BOX*, UINT)>(cl, 0x2A8)(cl, &to, 0u, 0u, 0u, &from, nullptr, 0u);
    }
    begin_pass(pso4, rt4[16]);
    draw(3u);
    for (UINT pattern = 0; pattern < 16u; ++pattern) {
        begin_pass(pso4, rt4[pattern]);
        set_mask(mask_for(pattern, sample_lanes));
        draw(3u);
    }
    const bool closed = SUCCEEDED(VtblCall<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
    VtblCall<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &cl);
    VtblCall<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, fence, 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
    if (done) CloseHandle(done);
    if (!closed || !finished) return fail("quad-mask draws did not close or complete");

    constexpr std::uint32_t kRedTexel = 0xFF0000FFu, kBlackTexel = 0xFF000000u;
    const auto lane_of = [](UINT x, UINT y) { return (x & 1u) | ((y & 1u) << 1u); };
    bool ok = true;
    void* rb_data = nullptr;
    VtblCall<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(readback, 0x40)(readback, 0u, nullptr, &rb_data);
    const auto* texels = static_cast<const std::uint32_t*>(rb_data);
    UINT bad1 = 0;
    for (UINT pattern = 0; texels && pattern < 16u; ++pattern)
        for (UINT y = 0; y < 8u; ++y)
            for (UINT x = 0; x < 8u; ++x) {
                const std::uint32_t expected = (pattern >> lane_of(x, y)) & 1u ? kRedTexel : kBlackTexel;
                if (texels[(pattern * 2048u + y * 256u) / 4u + x] != expected && bad1++ < 4u)
                    std::fprintf(stderr, "  1x pattern %u pixel (%u,%u) = 0x%08X\n", pattern, x, y,
                                 texels[(pattern * 2048u + y * 256u) / 4u + x]);
            }
    ok &= texels && bad1 == 0u;
    if (!texels || bad1) fail("quad pixels on a 1x target do not follow the quad mask");

    std::vector<std::uint32_t> reference, masked;
    std::string error;
    ok &= xsx::test::ReadTextureSamples(nat_dev, diag->UnwrapResourceNative(rt4[16].texture), reference, error);
    UINT edge_pixels = 0;
    for (UINT pixel = 0; pixel < 64u && reference.size() == 256u; ++pixel) {
        UINT covered = 0;
        for (UINT s = 0; s < 4u; ++s) covered += reference[pixel * 4u + s] == kRedTexel;
        edge_pixels += covered > 0u && covered < 4u;
    }
    if (!edge_pixels) ok = fail("the 4x reference has no partially covered edge pixel");
    UINT bad4 = 0;
    for (UINT pattern = 0; pattern < 16u && reference.size() == 256u; ++pattern) {
        if (!xsx::test::ReadTextureSamples(nat_dev, diag->UnwrapResourceNative(rt4[pattern].texture), masked, error)) {
            ok = fail("4x sample readback");
            break;
        }
        const UINT64 mask = mask_for(pattern, sample_lanes);
        for (UINT pixel = 0; pixel < 64u; ++pixel)
            for (UINT s = 0; s < 4u; ++s) {
                const UINT lane = lane_of(pixel % 8u, pixel / 8u);
                const bool enabled = (mask >> (16u * lane + s)) & 1u;
                const std::uint32_t expected = enabled ? reference[pixel * 4u + s] : kBlackTexel;
                if (masked[pixel * 4u + s] != expected && bad4++ < 4u)
                    std::fprintf(stderr, "  4x pattern %u pixel (%u,%u) sample %u = 0x%08X expected 0x%08X\n", pattern, pixel % 8u,
                                 pixel / 8u, s, masked[pixel * 4u + s], expected);
            }
    }
    if (bad4) ok = fail("samples on a 4x target do not follow the quad mask and the triangle edge");
    if (!error.empty()) std::fprintf(stderr, "  readback: %s\n", error.c_str());
    if (nat_dev->GetDeviceRemovedReason() != S_OK) ok = fail("quad-mask draws removed the device");

    for (void* obj : {pso1, pso4, rs, vb, readback, cl, alloc, queue, rt1.texture, rt1.heap})
        if (obj) VtblCall<RelFn>(obj, 0x10)(obj);
    for (const auto& t : rt4)
        for (void* obj : {t.texture, t.heap})
            if (obj) VtblCall<RelFn>(obj, 0x10)(obj);
    fence->Release();
    diag->SetAllowGameRootSignatures(false);
    diag->Release();
    VtblCall<RelFn>(dev, 0x10)(dev);
    if (ok)
        std::printf("[PASS] DEC-193 OMSetSampleMaskX on guest shaders: 16 quad patterns at 1x, per-sample lanes on a 4x edge (%u edge pixels)\n",
                    edge_pixels);
    return ok;
}

bool TestNativeDxilRootTableScope() {
    // Like the 52 compute shaders of XboxBvhBuilder.dll: root descriptors only, no heap indexing.
    const auto bounded = CompileHlslToSignedDxil(
        "RWByteAddressBuffer o : register(u0);\n"
        "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) { o.Store(id.x * 4, id.x); }\n",
        "main", ShaderStage::Compute, 6u);
    // Shader Model 6.6 dynamic resources index the descriptor heap directly.
    const auto indexed = CompileHlslToSignedDxil(
        "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
        "    RWByteAddressBuffer o = ResourceDescriptorHeap[id.x & 7];\n"
        "    o.Store(0, id.x);\n"
        "}\n",
        "main", ShaderStage::Compute, 6u);
    if (!bounded.success || !indexed.success) {
        std::fprintf(stderr, "[FAIL] DEC-198b native test shaders did not compile\n");
        return false;
    }
    ShaderRecompiler compiler;
    compiler.Initialize({}, 6);
    xsx::d3d::PipelineStages stages;
    const auto prepare = [&](const std::vector<std::uint8_t>& dxil) {
        const auto stage = stages.Intern(compiler, dxil.data(), dxil.size(), ShaderStage::Compute, {});
        return xsx::d3d::PipelineStages::Prepare(compiler, *stage, false);
    };
    const auto limited = prepare(bounded.bytecode);
    const auto heap = prepare(indexed.bytecode);
    bool ok = limited && limited->passthrough_native && limited->bounded_resource_tables &&
              limited->images_within_root_tables && xsx::d3d::StageLimitsResourcesToRootTables(*limited);
    ok &= heap && heap->passthrough_native && !heap->bounded_resource_tables &&
          !xsx::d3d::StageLimitsResourcesToRootTables(*heap);
    // Without its SFI0 part a native container proves nothing about heap indexing.
    RecompileResult stripped;
    stripped.passthrough_native = true;
    stripped.dxil_bytecode = bounded.bytecode;
    for (std::size_t i = 0; i + 4 <= stripped.dxil_bytecode.size(); ++i)
        if (std::memcmp(stripped.dxil_bytecode.data() + i, "SFI0", 4) == 0) std::memcpy(stripped.dxil_bytecode.data() + i, "XXXX", 4);
    ok &= !xsx::d3d::StageLimitsResourcesToRootTables(stripped);
    RecompileResult translated;
    translated.dxil_bytecode = bounded.bytecode;
    ok &= !xsx::d3d::StageLimitsResourcesToRootTables(translated);
    if (ok) std::printf("[PASS] DEC-198b native DXIL without heap indexing stays within its root tables\n");
    else std::fprintf(stderr, "[FAIL] DEC-198b native DXIL resource scope\n");
    return ok;
}

bool TestPkt18GraphicsIoAndGoldenImage() {
    if (!TestInactivePixelInputPacking()) {
        std::fprintf(stderr, "[FAIL] Inactive pixel input packing or projection cache isolation\n");
        return false;
    }
    std::printf("[PASS] Inactive pixel input packing, live input preservation and producer-specific cache\n");
    // 1. D3D12-Xbox-Device + Queue + CommandList erzeugen
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device, &dev_raw)) || !dev_raw) {
        std::fprintf(stderr, "[FAIL] PKT-18 D3D12XboxCreateDevice failed\n");
        return false;
    }

    using QIFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    VtblCall<QIFn>(dev_raw, 0x00)(dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag ? static_cast<ID3D12Device*>(diag->GetNativeDevice()) : nullptr;
    if (!nat_dev) {
        std::fprintf(stderr, "[FAIL] PKT-18 native ID3D12Device unavailable\n");
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* q_raw = nullptr;
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    VtblCall<CreateQFn>(dev_raw, 0x40)(dev_raw, &qd, xsx::d3d::kIidID3D12CommandQueue, &q_raw);

    ID3D12CommandAllocator* alloc = nullptr;
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    VtblCall<CreateAllocFn>(dev_raw, 0x48)(dev_raw, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));

    void* cl_raw = nullptr;
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**);
    VtblCall<CreateClFn>(dev_raw, 0x60)(dev_raw, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl_raw);

    // 2. Authentische ScarlettXdatFssm VS + PS Container bauen
    //    VS Input: POSITION0(reg=0, mask=0xF), TEXCOORD0(reg=1, mask=0xF), TEXCOORD1(reg=2, mask=0x1)
    //    VS Output / PS Input:
    //      - SV_Position (reg=0, sys=1, mask=0xF) -> auf reg=0 vor den Interpolanten!
    //      - COLOR0 (reg=1, sys=0, mask=0xF, PS rw_mask=0) -> unbenutztes Zwischen-Attribut!
    //      - TEXCOORD0 (reg=2, sys=0, mask=0x3) + TEXCOORD1 (reg=2, sys=0, mask=0xC) -> GETEILTES Register reg=2!
    //      - TEXCOORD2 (reg=3, sys=0, mask=0x1, interp_mode=1 nointerpolation) -> flaches Attribut!
    FssmBuildSpec vs_spec{};
    vs_spec.stage = ShaderStage::Vertex;
    vs_spec.inputs = {
        {"POSITION", 0u, 0u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u},
        {"TEXCOORD", 0u, 0u, 3u, 1u, 0x0Fu, 0x0Fu, 0u, 0u},
        {"TEXCOORD", 1u, 0u, 3u, 2u, 0x01u, 0x01u, 0u, 0u},
    };
    vs_spec.outputs = {
        {"SV_Position", 0u, 1u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u},
        {"COLOR",       0u, 0u, 3u, 1u, 0x0Fu, 0x0Fu, 0u, 0u},
        {"TEXCOORD",    0u, 0u, 3u, 2u, 0x03u, 0x03u, 0u, 0u},
        {"TEXCOORD",    1u, 0u, 3u, 2u, 0x0Cu, 0x0Cu, 0u, 0u},
        {"TEXCOORD",    2u, 0u, 3u, 3u, 0x01u, 0x01u, 1u, 0u},
    };
    // Fetch-Shader-Konvention: s_swappc_b64 -> POSITION0 in v4..v7, TEXCOORD0 in v8..v11, TEXCOORD1 in v12
    vs_spec.isa_words = {
        EncSop1(0x21u, 4u, 4u),                  // s_swappc_b64 s[4:5], s[4:5]
        EncVop1(1u, 15u, 240u),                  // v_mov_b32 v15, 0.5
        EncExp0(12u, 0xFu, false, true),         // exp pos0, v4, v5, v6, v7 done
        EncExp1(4u, 5u, 6u, 7u),
        EncExp0(32u, 0xFu, false, false),        // exp param0 (COLOR0 reg=1), v15, v15, v15, v15
        EncExp1(15u, 15u, 15u, 15u),
        EncExp0(33u, 0xFu, false, false),        // exp param1 (gepackte TEXCOORD0.xy + TEXCOORD1.zw auf reg=2!), v8..v11
        EncExp1(8u, 9u, 10u, 11u),
        EncExp0(34u, 0x1u, false, false),        // exp param2 (flaches TEXCOORD2.x auf reg=3!), v12
        EncExp1(12u, 0u, 0u, 0u),
        EncSopp(1u, 0)                           // s_endpgm
    };

    // PS: FSSM attr_to_isg_reg mappt attr0 -> reg=2 (ueberspringt SV_Position reg=0 UND unbenutztes COLOR0 reg=1!),
    //     attr1 -> reg=3 (flaches v_interp_mov_f32 Attribut), SPI_PS_INPUT_ADDR = 0x0302 (v2=POS_X, v3=POS_Y).
    FssmBuildSpec ps_spec{};
    ps_spec.stage = ShaderStage::Pixel;
    ps_spec.inputs = {
        {"SV_Position", 0u, 1u, 3u, 0u, 0x0Fu, 0x03u, 4u, 0u},
        {"COLOR",       0u, 0u, 3u, 1u, 0x0Fu, 0x00u, 2u, 0u},
        {"TEXCOORD",    0u, 0u, 3u, 2u, 0x03u, 0x03u, 2u, 0u},
        {"TEXCOORD",    1u, 0u, 3u, 2u, 0x0Cu, 0x0Cu, 2u, 0u},
        {"TEXCOORD",    2u, 0u, 3u, 3u, 0x01u, 0x01u, 1u, 0u},
    };
    ps_spec.outputs = {
        {"SV_Target", 0u, 64u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u},
        // Absichtlich KEIN SV_Depth in OSG1: prueft automatische SV_Depth-Deklaration aus exp mrtz (target=8)!
    };
    ps_spec.resources = {
        {static_cast<std::uint32_t>(PsvResourceType::SrvTyped), 0u, 0u, 0u, 2u, 0u}, // t0: Texture2D
        {static_cast<std::uint32_t>(PsvResourceType::Sampler),  0u, 0u, 0u, 0u, 0u}, // s0: SamplerState
    };
    ps_spec.ps_attr_to_isg_reg = {2u, 3u};
    ps_spec.spi_ps_input_addr = 0x0302u;
    ps_spec.table_bindings = {
        {0x300u, static_cast<std::uint32_t>(PsvResourceType::SrvTyped), 2u, 0u, 0u, 0u, 8u, 0u, 8u, 2u},
    };

    // PS ISA-Aufbau:
    //  0: s_load_dwordx8 s[16:23], s[8:9], null (T# fuer t0 laden)
    //  1..8: attr0.xyzw via v_interp_p1/p2_f32 in v4(u4x), v5(v4x), v6(u_norm), v7(z_depth) interpolieren
    //  9: attr1.x via v_interp_mov_f32 p0 in v8 laden (flacher Wert 0.625f vom Provoking Vertex 0!)
    // 10..15: Top-Left 8x8 Pixel-Kill: px = uint(v2), py = uint(v3), m = px | py -> v_cmpx_ge_u32 8, m (loescht EXEC fuer px<8 && py<8!)
    // 16..24: Intra-Quad divergenter Schachbrett-Zweig ((px ^ py) & 1 != 0):
    //         Beide Pfade fuehren image_sample (op=32, implizite Derivate!) auf [v4, v5] aus!
    //         Then-Pfad nutzt direkten SampleGrad/Sample, Else-Pfad ebenfalls -> beide MUESSEN Mip 2 (Blau = 1.0f, Rot = 0.0f) treffen!
    // 25..31: image_gather4_lz_o (op=87, dmask=0x1 GatherRed) bei UV (16.5/64, 16.5/64) mit dynamischem VGPR-Offset v13=0x013F (-1, +1) -> v16..v19!
    // 32..36: R = v6 (u_norm) + v10.r (0 aus Mip 2; waere 1.0 falls fehlerhaft Mip 0 Rot gelesen!),
    //         G = v16 (GatherRed mit Offset (-1,+1) = 0.8f; ohne Offset waere es 1.0f!),
    //         B = v12 (Mip 2 Blau = 1.0f),
    //         A = v8 (Flat attr1.x = 0.625f),
    //         exp mrtz (target=8) mit v7 (z_depth) + exp mrt0 compr done vm (target=0) mit v_cvt_pkrtz_f16_f32!
    ps_spec.isa_words = {
        EncSmem0(3u, 16u, 8u), EncSmem1(0x7Du, 0u),          // [0..1] s_load_dwordx8 s[16:23], s[8:9], null
        EncVintrp(0u, 4u, 0u, 0u, 0u),                       // [2] v_interp_p1_f32 v4, v0, attr0.x
        EncVintrp(1u, 4u, 0u, 0u, 1u),                       // [3] v_interp_p2_f32 v4, v1, attr0.x
        EncVintrp(0u, 5u, 0u, 1u, 0u),                       // [4] v_interp_p1_f32 v5, v0, attr0.y
        EncVintrp(1u, 5u, 0u, 1u, 1u),                       // [5] v_interp_p2_f32 v5, v1, attr0.y
        EncVintrp(0u, 6u, 0u, 2u, 0u),                       // [6] v_interp_p1_f32 v6, v0, attr0.z (gepacktes TEXCOORD1.x!)
        EncVintrp(1u, 6u, 0u, 2u, 1u),                       // [7] v_interp_p2_f32 v6, v1, attr0.z
        EncVintrp(0u, 7u, 0u, 3u, 0u),                       // [8] v_interp_p1_f32 v7, v0, attr0.w (gepacktes TEXCOORD1.y = z_depth!)
        EncVintrp(1u, 7u, 0u, 3u, 1u),                       // [9] v_interp_p2_f32 v7, v1, attr0.w
        EncVintrp(2u, 8u, 1u, 0u, 2u),                       // [10] v_interp_mov_f32 v8, p0, attr1.x (Flat 0.625f!)
        EncVop1(7u, 20u, 256u + 2u),                         // [11] v_cvt_u32_f32 v20, v2 (px = uint(SV_Position.x))
        EncVop1(7u, 21u, 256u + 3u),                         // [12] v_cvt_u32_f32 v21, v3 (py = uint(SV_Position.y))
        EncVop2(28u, 22u, 21u, 256u + 20u),                  // [13] v_or_b32 v22, v20, v21
        EncVopc(0xD6u, 22u, 128u + 8u),                      // [14] v_cmpx_le_u32(src0=8 <= src1=v22): op=0xD3! Wait: 0xD3 = v_cmpx_le_u32 (8 <= (px|py))!
    };
    // Korrigiere op fuer v_cmpx_le_u32: in gfx10 VOPC unsigned 32-bit ist base 0xC0 | 0x10 (cmpx) | 0x3 (LE) = 0xD3!
    ps_spec.isa_words.back() = EncVopc(0xD3u, 22u, 128u + 8u); // 8 <= (px | py) -> aktiv ausser wenn px < 8 && py < 8!

    // Schachbrett-Divergenz innerhalb jedes 2x2-Quads: v23 = (px ^ py) & 1; v_cmp_ne_u32 vcc, 0, v23 (0xC5)
    ps_spec.isa_words.push_back(EncVop2(29u, 23u, 21u, 256u + 20u)); // [15] v_xor_b32 v23, v20, v21
    ps_spec.isa_words.push_back(EncVop2(27u, 23u, 23u, 129u));       // [16] v_and_b32 v23, 1, v23
    ps_spec.isa_words.push_back(EncVopc(0xC5u, 23u, 128u));          // [17] v_cmp_lg_u32 vcc, 0, v23
    ps_spec.isa_words.push_back(EncSopp(6u, 3));                     // [18] s_cbranch_vccz +3 -> springt zu else-image_sample!
    // Then-Pfad (2dw MIMG + 1dw s_branch = 3 dwords):
    ps_spec.isa_words.push_back(EncMimg0(32u, 0xFu, 1u, 0u));        // [19..20] image_sample v[9:12], v[4:5], s[16:23], s[24:27]
    ps_spec.isa_words.push_back(EncMimg1(4u, 9u, 4u, 6u));
    ps_spec.isa_words.push_back(EncSopp(2u, 2));                     // [21] s_branch +2 -> ueberspringt else-image_sample (2 dwords)
    // Else-Pfad (2dw MIMG):
    ps_spec.isa_words.push_back(EncMimg0(32u, 0xFu, 1u, 0u));        // [22..23] image_sample v[9:12], v[4:5], s[16:23], s[24:27]
    ps_spec.isa_words.push_back(EncMimg1(4u, 9u, 4u, 6u));

    // image_gather4_lz_o (op=87, dmask=0x1 GatherRed) mit v13 = 0x013F (dx=-1, dy=+1), v14 = 16.5/64, v15 = 16.5/64
    ps_spec.isa_words.push_back(EncVop1(1u, 13u, 255u));
    ps_spec.isa_words.push_back(0x0000013Fu);
    ps_spec.isa_words.push_back(EncVop1(1u, 14u, 255u));
    ps_spec.isa_words.push_back(F32Bits(16.5f / 64.0f));
    ps_spec.isa_words.push_back(EncVop1(1u, 15u, 255u));
    ps_spec.isa_words.push_back(F32Bits(16.5f / 64.0f));
    ps_spec.isa_words.push_back(EncMimg0(87u, 0x1u, 1u, 0u));        // image_gather4_lz_o v[16:19], v[13:15], s[16:23], s[24:27] dmask:0x1
    ps_spec.isa_words.push_back(EncMimg1(13u, 16u, 4u, 6u));

    // R = saturate(v6 + v9) (v9 ist Sample.r: 0.0 bei Mip 2 Blau, 1.0 falls fehlerhaft Mip 0 Rot!)
    // G = v16 (GatherRed mit Offset (-1,+1) -> alle 4 Texel im verschobenen 2x2-Block sind 204/255 = 0.8f!)
    // B = v11 (Sample.b -> 1.0f aus Mip 2 Blau!)
    // A = v8  (Flat attr1.x -> 0.625f!)
    ps_spec.isa_words.push_back(EncVop2(3u, 24u, 9u, 256u + 6u));    // v_add_f32 v24, v6, v9
    ps_spec.isa_words.push_back(EncVop2(47u, 25u, 16u, 256u + 24u)); // v_cvt_pkrtz_f16_f32 v25, v24, v16 (RG)
    ps_spec.isa_words.push_back(EncVop2(47u, 26u, 8u, 256u + 11u));  // v_cvt_pkrtz_f16_f32 v26, v11, v8  (BA)
    ps_spec.isa_words.push_back(EncExp0(8u, 0x1u, false, false, true)); // exp mrtz, v7, off, off, off vm (SV_Depth!)
    ps_spec.isa_words.push_back(EncExp1(7u, 0u, 0u, 0u));
    ps_spec.isa_words.push_back(EncExp0(0u, 0xFu, true, true, true));   // exp mrt0, v25, v25, v26, v26 done compr vm
    ps_spec.isa_words.push_back(EncExp1(25u, 26u, 0u, 0u));
    ps_spec.isa_words.push_back(EncSopp(1u, 0));                        // s_endpgm

    const auto vs_dxbc = BuildScarlettFssmDxbc(vs_spec);
    const auto ps_dxbc = BuildScarlettFssmDxbc(ps_spec);

    // Vorab im Strict-Modus pruefen: 0 dropped_instructions, ContainerKind == ScarlettXdatFssm!
    {
        ShaderRecompiler strict_rec;
        strict_rec.Initialize({}, 6u);
        strict_rec.SetStrictValidation(true);
        const auto vr = strict_rec.Recompile(vs_dxbc.data(), vs_dxbc.size(), ShaderStage::Vertex);
        const auto pr = strict_rec.Recompile(ps_dxbc.data(), ps_dxbc.size(), ShaderStage::Pixel);
        if (!vr.success || vr.dropped_inst_count != 0u || vr.source_kind != ContainerKind::ScarlettXdatFssm ||
            !pr.success || pr.dropped_inst_count != 0u || pr.source_kind != ContainerKind::ScarlettXdatFssm) {
            std::fprintf(stderr, "[FAIL] PKT-18 strict recompile failed: VS(ok=%d drop=%u diag=%s) PS(ok=%d drop=%u diag=%s)\n",
                         vr.success ? 1 : 0, vr.dropped_inst_count, vr.diagnostic.c_str(),
                         pr.success ? 1 : 0, pr.dropped_inst_count, pr.diagnostic.c_str());
            return false;
        }
    }

    // 3. RootSignature (t0 DescriptorTable + Static Point-Wrap Sampler s0 + AllowInputAssemblerInputLayout)
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = 1;
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rp.DescriptorTable = {1, &srv_range};
    rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderRegister = 0;
    ss.RegisterSpace = 0;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_ROOT_SIGNATURE_DESC rs_desc{};
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &rp;
    rs_desc.NumStaticSamplers = 1;
    rs_desc.pStaticSamplers = &ss;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto p_ser = reinterpret_cast<PfnSer>(reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
    ID3DBlob* rs_blob = nullptr;
    p_ser(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr);
    ID3D12RootSignature* rs = nullptr;
    nat_dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs));
    rs_blob->Release();

    // 4. Graphics PSO mit InputLayout, VS, PS, DepthEnable=TRUE (ALWAYS write), RGBA8 RT + D32_FLOAT DSV
    struct Vertex {
        float pos[4];
        float tc0[4];
        float tc1;
    };
    const D3D12_INPUT_ELEMENT_DESC ia_elems[3] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT,          0, 32, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    D3D12_DEPTH_STENCIL_DESC ds_state{};
    ds_state.DepthEnable = TRUE;
    ds_state.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    ds_state.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;

    struct GoldenPsoStream {
        StreamSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
        StreamSubobject<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT> ia;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        StreamSubobject<D3D12_DEPTH_STENCIL_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL> ds;
        StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
        StreamSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
        StreamSubobject<DXGI_FORMAT, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT> dsv;
    } stream{};
    stream.rs.inner = rs;
    stream.ia.inner = {ia_elems, 3u};
    stream.vs.inner = {vs_dxbc.data(), vs_dxbc.size()};
    stream.ps.inner = {ps_dxbc.data(), ps_dxbc.size()};
    stream.ds.inner = ds_state;
    stream.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.rtvs.inner.NumRenderTargets = 1;
    stream.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    stream.dsv.inner = DXGI_FORMAT_D32_FLOAT;

    D3D12_PIPELINE_STATE_STREAM_DESC stream_desc{sizeof(stream), &stream};
    void* gfx_pso = nullptr;
    using CreateStreamPsoFn = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
    const HRESULT hr_pso = VtblCall<CreateStreamPsoFn>(dev_raw, 0x2B0)(
        dev_raw, &stream_desc, xsx::d3d::kIidID3D12PipelineState, &gfx_pso);
    if (FAILED(hr_pso) || !gfx_pso) {
        std::fprintf(stderr, "[FAIL] PKT-18 Graphics PSO creation failed (hr=0x%08lX)\n", static_cast<unsigned long>(hr_pso));
        return false;
    }

    // One guest mesh group publishes three vertices and a single indexed triangle.
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 mesh_features{};
    const bool mesh_supported = SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7,
        &mesh_features, sizeof(mesh_features))) && mesh_features.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1;
    void* half_pso = nullptr;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 opts3{};
    if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &opts3, sizeof(opts3))) &&
        opts3.BarycentricsSupported) {
        FssmBuildSpec vs{};
        vs.stage = ShaderStage::Vertex;
        vs.inputs = vs_spec.inputs;
        vs.outputs = {{"SV_Position", 0, 1, 3, 0}, {"COLOR", 5, 0, 3, 1}, {"TEXCOORD", 3, 0, 6, 2},
                      {"TEXCOORD", 21, 0, 6, 3}, {"TEXCOORD", 29, 0, 6, 6, 7, 7}};
        vs.export_to_osg_reg = {2, 3};
        vs.packed_rows = (1u << 2) | (1u << 3);
        vs.isa_words = {EncSop1(0x21, 4, 4), EncExp0(12, 15, false, false), EncExp1(4, 5, 6, 7),
                        EncExp0(32, 15, false, false), EncExp1(8, 9, 10, 11),
                        EncExp0(33, 15, false, true), EncExp1(8, 9, 10, 11), EncSopp(1, 0)};
        FssmBuildSpec ps{};
        ps.stage = ShaderStage::Pixel;
        ps.spi_ps_input_addr = 2;
        ps.inputs = {vs.outputs[0], vs.outputs[1], {"TEXCOORD", 3, 0, 6, 4},
                     {"TEXCOORD", 21, 0, 6, 5, 7, 7}, {"TEXCOORD", 13, 0, 3, 9, 15, 0}};
        ps.outputs = {{"SV_Target", 0, 64, 3, 0}};
        ps.ps_attr_to_isg_reg = {4};
        ps.packed_rows = 1u << 4;
        ps.isa_words = {
            EncVop1(1, 9, 255), 0x38000000u,          // high half = 0.5 as explicit P1LV addend
            0xD7420006u, 0x00020000u,                // P1LL: v6 = P0.low + I * P10.low
            0xD7430007u, 0x04260100u,                // P1LV: v7 = v9.high + I * P10.high
            0xD75A000Au, 0x041A0200u,                // P2: v10.lo = v6 + J * P20.low
            0xD75A400Au, 0x041E0300u,                // P2: v10.hi = v7 + J * P20.high, preserve low
            EncVop2(22, 11, 10, 144),               // shift v10 right by 16
            EncVop1(11, 10, 266), EncVop1(11, 11, 267), EncVop1(1, 12, 242),
            EncExp0(0, 15, false, true), EncExp1(10, 11, 6, 12), EncSopp(1, 0)
        };
        auto half_vs = BuildScarlettFssmDxbc(vs), half_ps = BuildScarlettFssmDxbc(ps);
        ParsedShaderContainer producer, consumer;
        if (!ParseShaderContainer(half_vs.data(), half_vs.size(), vs.stage, producer) ||
            !ParseShaderContainer(half_ps.data(), half_ps.size(), ps.stage, consumer) ||
            producer.outputs.size() != 4 || consumer.inputs.size() != 4 ||
            producer.outputs.back().semantic_index != 21 || producer.outputs.back().NativeMask() != 15) {
            std::fprintf(stderr, "[FAIL] Logical FP16 rows survived outside the physical shader interface\n");
            return false;
        }
        auto half_stream = stream;
        half_stream.vs.inner = {half_vs.data(), half_vs.size()};
        half_stream.ps.inner = {half_ps.data(), half_ps.size()};
        half_stream.ds.inner.DepthEnable = FALSE;
        half_stream.dsv.inner = DXGI_FORMAT_UNKNOWN;
        D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(half_stream), &half_stream};
        if (FAILED(VtblCall<CreateStreamPsoFn>(dev_raw, 0x2B0)(
                dev_raw, &desc, xsx::d3d::kIidID3D12PipelineState, &half_pso)) || !half_pso) return false;
    }
    void* mesh_pso = nullptr;
    if (mesh_supported) {
        FssmBuildSpec ms{};
        ms.stage = ShaderStage::Mesh;
        ms.outputs = {{"SV_Position", 0u, 1u, 3u, 0u}, {"COLOR", 0u, 0u, 3u, 1u}};
        ms.isa_words = {
            EncSop1(3u,124u,255u), 0x1003u, EncSopp(16u,9), // m0 = 1 primitive, 3 vertices
            EncVop2(27u,1u,5u,129u), EncVop2(22u,2u,5u,129u), EncVop2(27u,2u,2u,129u),
            EncVop1(6u,1u,257u), EncVop1(6u,2u,258u), // x,y from the group thread index
            EncVop2(3u,1u,1u,241u), EncVop2(3u,2u,2u,241u),
            EncVop1(1u,3u,128u), EncVop1(1u,4u,242u), // z=0, w=1
            // RDNA2 primitive connectivity: indices (0,1,2) with all three edge flags set.
            EncVop1(1u,6u,255u), 0x00200400u | (1u << 9) | (1u << 19) | (1u << 29),
            EncVop1(1u,7u,240u), EncVop1(1u,8u,255u), 0x3e800000u,
            EncExp0(20u,1u,false,false), EncExp1(6u,0u,0u,0u),
            EncExp0(12u,15u,false,false), EncExp1(1u,2u,3u,4u),
            EncExp0(32u,15u,false,true), EncExp1(7u,8u,4u,4u), EncSopp(1u,0)
        };
        const auto ms_dxbc = BuildScarlettFssmDxbc(ms);
        ShaderRecompiler mesh_recompiler;
        mesh_recompiler.Initialize({}, 6u);
        mesh_recompiler.SetStrictValidation(true);
        const auto translated = mesh_recompiler.Recompile(ms_dxbc.data(), ms_dxbc.size(), ShaderStage::Mesh);
        if (!translated.success || translated.dropped_inst_count != 0u) {
            std::fprintf(stderr, "[FAIL] Mesh golden translation: %s\n", translated.diagnostic.c_str());
            return false;
        }
        const auto mesh_ps = CompileHlslToSignedDxil("float4 main(float4 c:COLOR0):SV_Target{return c;}",
                                                     "main", ShaderStage::Pixel);
        const auto host_ps = mesh_recompiler.Recompile(mesh_ps.bytecode.data(), mesh_ps.bytecode.size(), ShaderStage::Pixel);
        if (!host_ps.passthrough_native || host_ps.dxil_bytecode != mesh_ps.bytecode) {
            std::fprintf(stderr, "[FAIL] Native pixel shader changed during mesh pipeline translation\n");
            return false;
        }
        struct {
            StreamSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> root;
            StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS> ms;
            StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
            StreamSubobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> raster;
            StreamSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> targets;
        } mesh_stream{};
        mesh_stream.root.inner = rs;
        mesh_stream.ms.inner = {ms_dxbc.data(), ms_dxbc.size()};
        mesh_stream.ps.inner = {mesh_ps.bytecode.data(), mesh_ps.bytecode.size()};
        mesh_stream.raster.inner.FillMode = D3D12_FILL_MODE_SOLID;
        mesh_stream.raster.inner.CullMode = D3D12_CULL_MODE_NONE;
        mesh_stream.raster.inner.DepthClipEnable = TRUE;
        mesh_stream.targets.inner = stream.rtvs.inner;
        D3D12_PIPELINE_STATE_STREAM_DESC ms_desc{sizeof(mesh_stream), &mesh_stream};
        if (!mesh_ps.success || FAILED(VtblCall<CreateStreamPsoFn>(dev_raw, 0x2B0)(
                dev_raw, &ms_desc, xsx::d3d::kIidID3D12PipelineState, &mesh_pso)) || !mesh_pso) {
            std::fprintf(stderr, "[FAIL] Mesh golden pipeline creation\n");
            return false;
        }
    }

    // 5. Ressourcen anlegen: 64x64x7 Multi-Mip-Textur, VertexBuffer, 64x64 RT, 64x64 Depth, Readback-Puffer
    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_HEAP_PROPERTIES hp_up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK};

    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = 64;
    tex_desc.Height = 64;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 7;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc.SampleDesc = {1, 0};

    ID3D12Resource* mip_tex = nullptr;
    nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&mip_tex));

    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[7]{};
    UINT num_rows[7]{};
    UINT64 row_sizes[7]{};
    UINT64 total_up_bytes = 0ULL;
    nat_dev->GetCopyableFootprints(&tex_desc, 0, 7, 0ULL, layouts, num_rows, row_sizes, &total_up_bytes);

    D3D12_RESOURCE_DESC buf_desc{};
    buf_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf_desc.Width = total_up_bytes + 4096ULL;
    buf_desc.Height = 1;
    buf_desc.DepthOrArraySize = 1;
    buf_desc.MipLevels = 1;
    buf_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buf_desc.SampleDesc = {1, 0};

    // The vertex buffer is bound through the title command list: a title buffer (PKT-27, RA P1-02).
    auto up_title = xsx::test::CreateTitleBuffer(dev_raw, diag, D3D12_HEAP_TYPE_UPLOAD, buf_desc.Width, buf_desc.Flags,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource* up_buf = up_title.native;

    std::uint8_t* up_ptr = nullptr;
    up_buf->Map(0, nullptr, reinterpret_cast<void**>(&up_ptr));
    for (UINT mip = 0u; mip < 7u; ++mip) {
        const UINT mw = (std::max)(1u, 64u >> mip);
        const UINT mh = (std::max)(1u, 64u >> mip);
        for (UINT y = 0u; y < mh; ++y) {
            auto* row = up_ptr + layouts[mip].Offset + static_cast<std::size_t>(y) * layouts[mip].Footprint.RowPitch;
            for (UINT x = 0u; x < mw; ++x) {
                std::uint8_t rgba[4] = {255u, 255u, 0u, 255u}; // Mip 3..6: Gelb
                if (mip == 0u) {
                    // Mip 0: Rot (255,0,0), AUSSER im verschobenen Gather-2x2-Fenster [14..15]x[17..18] -> R = 204!
                    const std::uint8_t r_val = (x >= 14u && x <= 15u && y >= 17u && y <= 18u) ? 204u : 255u;
                    rgba[0] = r_val; rgba[1] = 0u; rgba[2] = 0u; rgba[3] = 255u;
                } else if (mip == 1u) {
                    rgba[0] = 0u; rgba[1] = 255u; rgba[2] = 0u; rgba[3] = 255u; // Mip 1: Gruen
                } else if (mip == 2u) {
                    rgba[0] = 0u; rgba[1] = 0u; rgba[2] = 255u; rgba[3] = 255u; // Mip 2: Blau!
                }
                std::memcpy(row + x * 4u, rgba, 4u);
            }
        }
    }

    // Fullscreen-Dreieck im VB bei Offset total_up_bytes (256-Byte-aligned)
    const UINT64 vb_off = (total_up_bytes + 255ULL) & ~255ULL;
    // Screen x in [0..64], y in [0..64]:
    // NDC: v0=(-1, 1) [top-left], v1=(3, 1) [top-right*2], v2=(-1, -3) [bottom-left*2]
    // tc0.xy = (0..8) -> ueber [0..64] Pixel läuft UV von 0..4 (4x Minifikation -> exakt Mip 2!)
    // tc0.z  = u_norm (0..2 -> ueber [0..64] Pixel von 0.0 bis 1.0)
    // tc0.w  = z_depth (0.25 + 0.5 * v_norm -> von 0.25 oben bis 0.75 unten!)
    // tc1    = Flat-Attribut: v0=0.625f, v1=0.125f, v2=0.875f (Provoking Vertex 0 -> ueberall 0.625f!)
    const Vertex verts[3] = {
        {{-1.0f,  1.0f, 0.5f, 1.0f}, {0.0f, 0.0f, 0.0f, 0.25f}, 0.625f},
        {{ 3.0f,  1.0f, 0.5f, 1.0f}, {8.0f, 0.0f, 2.0f, 0.25f}, 0.125f},
        {{-1.0f, -3.0f, 0.5f, 1.0f}, {0.0f, 8.0f, 0.0f, 1.25f}, 0.875f},
    };
    std::memcpy(up_ptr + vb_off, verts, sizeof(verts));
    const Vertex half_vertices[] = {
        {{-1, 1, 0, 1}, {std::bit_cast<float>(0x3A003000u)}},
        {{ 6, 2, 0, 2}, {std::bit_cast<float>(0x34003B00u)}},
        {{-4,-12,0, 4}, {std::bit_cast<float>(0x3C003600u)}}
    };
    std::memcpy(up_ptr + vb_off + sizeof(verts), half_vertices, sizeof(half_vertices));
    up_buf->Unmap(0, nullptr);

    using CreateCommFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateHeapFn = HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using GetCpuStartFn = std::uint64_t(WINAPI*)(void*);
    using GetGpuStartFn = std::uint64_t(WINAPI*)(void*);
    using CreateRtvFn = void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t);
    using CreateDsvFn = void(WINAPI*)(void*, void*, const D3D12_DEPTH_STENCIL_VIEW_DESC*, std::uint64_t);

    D3D12_RESOURCE_DESC rt_desc{};
    rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_desc.Width = 64;
    rt_desc.Height = 64;
    rt_desc.DepthOrArraySize = 1;
    rt_desc.MipLevels = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc = {1, 0};
    rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE rt_clear{};
    rt_clear.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_clear.Color[0] = 32.0f / 255.0f;
    rt_clear.Color[1] = 64.0f / 255.0f;
    rt_clear.Color[2] = 96.0f / 255.0f;
    rt_clear.Color[3] = 1.0f;
    void* rt = nullptr;
    VtblCall<CreateCommFn>(dev_raw, 0xD8)(dev_raw, &hp_def, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, &rt_clear, xsx::d3d::kIidID3D12Resource, &rt);

    D3D12_RESOURCE_DESC ds_desc = rt_desc;
    ds_desc.Format = DXGI_FORMAT_D32_FLOAT;
    ds_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE ds_clear{};
    ds_clear.Format = DXGI_FORMAT_D32_FLOAT;
    ds_clear.DepthStencil.Depth = 1.0f;
    void* ds_tex = nullptr;
    VtblCall<CreateCommFn>(dev_raw, 0xD8)(dev_raw, &hp_def, D3D12_HEAP_FLAG_NONE, &ds_desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &ds_clear, xsx::d3d::kIidID3D12Resource, &ds_tex);

    D3D12_RESOURCE_DESC rb_desc = buf_desc;
    constexpr UINT64 mesh_readback_offset = 64ULL * 256ULL * 2ULL;
    const UINT64 half_readback_offset = mesh_readback_offset + (mesh_supported ? 64ULL * 256ULL : 0ULL);
    rb_desc.Width = half_readback_offset + (half_pso ? 64ULL * 256ULL : 0ULL);
    ID3D12Resource* rb_buf = nullptr;
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb_buf));

    // RTV, DSV & Shader-Visible SRV Descriptor Heaps
    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC dsv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    D3D12_DESCRIPTOR_HEAP_DESC srv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    void* rtv_heap = nullptr;
    void* dsv_heap = nullptr;
    ID3D12DescriptorHeap* srv_heap = nullptr;
    VtblCall<CreateHeapFn>(dev_raw, 0x70)(dev_raw, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
    VtblCall<CreateHeapFn>(dev_raw, 0x70)(dev_raw, &dsv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &dsv_heap);
    nat_dev->CreateDescriptorHeap(&srv_hd, IID_PPV_ARGS(&srv_heap));
    (void)GetGpuStartFn{};

    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{static_cast<SIZE_T>(VtblCall<GetCpuStartFn>(rtv_heap, 0x48)(rtv_heap))};
    const D3D12_CPU_DESCRIPTOR_HANDLE dsv_h{static_cast<SIZE_T>(VtblCall<GetCpuStartFn>(dsv_heap, 0x48)(dsv_heap))};
    VtblCall<CreateRtvFn>(dev_raw, 0xA0)(dev_raw, rt, nullptr, static_cast<std::uint64_t>(rtv_h.ptr));
    VtblCall<CreateDsvFn>(dev_raw, 0xA8)(dev_raw, ds_tex, nullptr, static_cast<std::uint64_t>(dsv_h.ptr));

    D3D12_SHADER_RESOURCE_VIEW_DESC srv_d{};
    srv_d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srv_d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    srv_d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv_d.Texture2D.MipLevels = 7;
    nat_dev->CreateShaderResourceView(mip_tex, &srv_d, srv_heap->GetCPUDescriptorHandleForHeapStart());

    // 6. Aufzeichnen & Rendern auf der RTX 4080
    alloc->Reset();
    using ResetFn = HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*);
    using CopyTexFn = void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);
    using BarrierFn = void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    using ClearRtvFn = void(WINAPI*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT, const D3D12_RECT*);
    using ClearDsvFn = void(WINAPI*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT*);
    using SetHeapsFn = void(WINAPI*)(void*, UINT, ID3D12DescriptorHeap* const*);
    using SetGRsFn = void(WINAPI*)(void*, ID3D12RootSignature*);
    using SetGTableFn = void(WINAPI*)(void*, UINT, D3D12_GPU_DESCRIPTOR_HANDLE);
    using SetTopoFn = void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY);
    using SetVbFn = void(WINAPI*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*);
    using SetVpFn = void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*);
    using SetScFn = void(WINAPI*)(void*, UINT, const D3D12_RECT*);
    using SetRtFn = void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
    using DrawFn = void(WINAPI*)(void*, UINT, UINT, UINT, UINT);
    using CloseFn = HRESULT(WINAPI*)(void*);
    using ExecFn = void(WINAPI*)(void*, UINT, void* const*);
    using SigFn = HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64);
    using RelFn = ULONG(WINAPI*)(void*);

    VtblCall<ResetFn>(cl_raw, 0x50)(cl_raw, alloc, gfx_pso);

    // Mip-Level 0..6 in mip_tex kopieren
    for (UINT mip = 0u; mip < 7u; ++mip) {
        D3D12_TEXTURE_COPY_LOCATION dst_l{mip_tex, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        dst_l.SubresourceIndex = mip;
        D3D12_TEXTURE_COPY_LOCATION src_l{up_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        src_l.PlacedFootprint = layouts[mip];
        VtblCall<CopyTexFn>(cl_raw, 0x80)(cl_raw, &dst_l, 0u, 0u, 0u, &src_l, nullptr);
    }

    D3D12_RESOURCE_BARRIER tex_bar{};
    tex_bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    tex_bar.Transition = {mip_tex, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
    VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1u, &tex_bar);

    VtblCall<ClearRtvFn>(cl_raw, 0x1A0)(cl_raw, rtv_h, rt_clear.Color, 0u, nullptr);
    VtblCall<ClearDsvFn>(cl_raw, 0x198)(cl_raw, dsv_h, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0u, 0u, nullptr);

    ID3D12DescriptorHeap* heaps[1] = {srv_heap};
    VtblCall<SetHeapsFn>(cl_raw, 0x100)(cl_raw, 1u, heaps);
    VtblCall<SetGRsFn>(cl_raw, 0x110)(cl_raw, rs);
    VtblCall<SetGTableFn>(cl_raw, 0x120)(cl_raw, 0u, srv_heap->GetGPUDescriptorHandleForHeapStart());
    VtblCall<SetTopoFn>(cl_raw, 0xA0)(cl_raw, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    D3D12_VERTEX_BUFFER_VIEW vbv{up_title.va + vb_off, sizeof(verts), sizeof(Vertex)};
    VtblCall<SetVbFn>(cl_raw, 0x180)(cl_raw, 0u, 1u, &vbv);

    D3D12_VIEWPORT vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, 64, 64};
    VtblCall<SetVpFn>(cl_raw, 0xA8)(cl_raw, 1u, &vp);
    VtblCall<SetScFn>(cl_raw, 0xB0)(cl_raw, 1u, &sc);
    VtblCall<SetRtFn>(cl_raw, 0x190)(cl_raw, 1u, &rtv_h, TRUE, &dsv_h);
    VtblCall<DrawFn>(cl_raw, 0x60)(cl_raw, 3u, 1u, 0u, 0u);

    D3D12_RESOURCE_BARRIER post_bars[2]{};
    post_bars[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    post_bars[0].Transition = {static_cast<ID3D12Resource*>(rt), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    post_bars[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    post_bars[1].Transition = {static_cast<ID3D12Resource*>(ds_tex), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE};
    VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 2u, post_bars);

    D3D12_TEXTURE_COPY_LOCATION rb_rt_dst{rb_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    rb_rt_dst.PlacedFootprint.Offset = 0ULL;
    rb_rt_dst.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256};
    D3D12_TEXTURE_COPY_LOCATION rt_src{static_cast<ID3D12Resource*>(rt), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    VtblCall<CopyTexFn>(cl_raw, 0x80)(cl_raw, &rb_rt_dst, 0u, 0u, 0u, &rt_src, nullptr);

    D3D12_TEXTURE_COPY_LOCATION rb_ds_dst{rb_buf, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    nat_dev->GetCopyableFootprints(&ds_desc, 0u, 1u, 64ULL * 256ULL, &rb_ds_dst.PlacedFootprint, nullptr, nullptr, nullptr);
    D3D12_TEXTURE_COPY_LOCATION ds_src{static_cast<ID3D12Resource*>(ds_tex), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    VtblCall<CopyTexFn>(cl_raw, 0x80)(cl_raw, &rb_ds_dst, 0u, 0u, 0u, &ds_src, nullptr);

    if (half_pso) {
        auto to_render = post_bars[0];
        std::swap(to_render.Transition.StateBefore, to_render.Transition.StateAfter);
        VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1, &to_render);
        VtblCall<ClearRtvFn>(cl_raw, 0x1A0)(cl_raw, rtv_h, rt_clear.Color, 0, nullptr);
        VtblCall<SetRtFn>(cl_raw, 0x190)(cl_raw, 1, &rtv_h, TRUE, nullptr);
        using SetPipelineFn = void(WINAPI*)(void*, void*);
        VtblCall<SetPipelineFn>(cl_raw, 0xC8)(cl_raw, half_pso);
        auto vb = vbv;
        vb.BufferLocation += sizeof(verts);
        VtblCall<SetVbFn>(cl_raw, 0x180)(cl_raw, 0, 1, &vb);
        VtblCall<DrawFn>(cl_raw, 0x60)(cl_raw, 3, 1, 0, 0);
        VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1, &post_bars[0]);
        auto dst = rb_rt_dst;
        dst.PlacedFootprint.Offset = half_readback_offset;
        VtblCall<CopyTexFn>(cl_raw, 0x80)(cl_raw, &dst, 0, 0, 0, &rt_src, nullptr);
    }

    if (mesh_pso) {
        auto to_render = post_bars[0];
        std::swap(to_render.Transition.StateBefore, to_render.Transition.StateAfter);
        VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1u, &to_render);
        VtblCall<ClearRtvFn>(cl_raw, 0x1A0)(cl_raw, rtv_h, rt_clear.Color, 0u, nullptr);
        VtblCall<SetRtFn>(cl_raw, 0x190)(cl_raw, 1u, &rtv_h, TRUE, nullptr);
        using SetPipelineFn = void(WINAPI*)(void*, void*);
        using DispatchMeshFn = void(WINAPI*)(void*, UINT, UINT, UINT);
        VtblCall<SetPipelineFn>(cl_raw, 0xC8)(cl_raw, mesh_pso);
        const auto mesh_before = xsx::GlobalTelemetry().mesh_dispatches_executed.load();
        VtblCall<DispatchMeshFn>(cl_raw, 0x408)(cl_raw, 1u, 1u, 1u);
        if (xsx::GlobalTelemetry().mesh_dispatches_executed.load() != mesh_before + 1) {
            std::fprintf(stderr, "[FAIL] Mesh golden dispatch did not reach the native command list\n");
            return false;
        }
        VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1u, &post_bars[0]);
        auto mesh_dst = rb_rt_dst;
        mesh_dst.PlacedFootprint.Offset = mesh_readback_offset;
        VtblCall<CopyTexFn>(cl_raw, 0x80)(cl_raw, &mesh_dst, 0u, 0u, 0u, &rt_src, nullptr);
    }

    VtblCall<CloseFn>(cl_raw, 0x48)(cl_raw);
    void* lists[1] = {cl_raw};
    VtblCall<ExecFn>(q_raw, 0x50)(q_raw, 1u, lists);

    ID3D12Fence* fence = nullptr;
    nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    VtblCall<SigFn>(q_raw, 0x80)(q_raw, fence, 1ULL);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fence->GetCompletedValue() < 1ULL) {
        fence->SetEventOnCompletion(1ULL, ev);
        WaitForSingleObject(ev, 5000);
    }
    if (ev) CloseHandle(ev);
    fence->Release();

    // 6b. PKT-25 Float MRT Color-Export Clamp Golden-Image (Xbox CB NaN -> 0.0f, +-Inf/100000 -> +-65024.0f)
    {
        FssmBuildSpec f_vs_spec{};
        f_vs_spec.stage = ShaderStage::Vertex;
        f_vs_spec.inputs = {{"POSITION", 0u, 0u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u}};
        f_vs_spec.outputs = {{"SV_Position", 0u, 1u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u}};
        f_vs_spec.isa_words = {
            EncSop1(0x21u, 4u, 4u),
            EncExp0(12u, 0xFu, false, true),
            EncExp1(4u, 5u, 6u, 7u),
            EncSopp(1u, 0)
        };
        FssmBuildSpec f_ps_spec{};
        f_ps_spec.stage = ShaderStage::Pixel;
        f_ps_spec.outputs = {{"SV_Target", 0u, 64u, 3u, 0u, 0x0Fu, 0x0Fu, 0u, 0u}};
        f_ps_spec.spi_ps_input_addr = 0x0002u;
        f_ps_spec.isa_words = {
            EncVop1(1u, 4u, 255u), 0x7FC00001u,               // qNaN -> 0.0f
            EncVop1(1u, 5u, 255u), F32Bits(100000.0f),        // +100000.0f -> +65024.0f
            EncVop1(1u, 6u, 255u), F32Bits(-100000.0f),       // -100000.0f -> -65024.0f
            EncVop1(1u, 7u, 255u), 0x7F800000u,               // +Inf -> +65024.0f
            EncExp0(0u, 0xFu, false, true, true),
            EncExp1(4u, 5u, 6u, 7u),
            EncSopp(1u, 0)
        };
        const auto f_vs = BuildScarlettFssmDxbc(f_vs_spec);
        const auto f_ps = BuildScarlettFssmDxbc(f_ps_spec);

        D3D12_ROOT_SIGNATURE_DESC f_rs_d{0, nullptr, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
        auto p_ser_f = reinterpret_cast<PfnSer>(reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
        ID3DBlob* f_rs_blob = nullptr;
        p_ser_f(&f_rs_d, D3D_ROOT_SIGNATURE_VERSION_1, &f_rs_blob, nullptr);
        ID3D12RootSignature* f_rs = nullptr;
        nat_dev->CreateRootSignature(0, f_rs_blob->GetBufferPointer(), f_rs_blob->GetBufferSize(), IID_PPV_ARGS(&f_rs));
        f_rs_blob->Release();

        const D3D12_INPUT_ELEMENT_DESC f_ia[1] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        };
        struct FloatClampPsoStream {
            StreamSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
            StreamSubobject<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT> ia;
            StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
            StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
            StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
            StreamSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
        } f_stream{};
        f_stream.rs.inner = f_rs;
        f_stream.ia.inner = {f_ia, 1u};
        f_stream.vs.inner = {f_vs.data(), f_vs.size()};
        f_stream.ps.inner = {f_ps.data(), f_ps.size()};
        f_stream.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        f_stream.rtvs.inner.NumRenderTargets = 1u;
        f_stream.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
        D3D12_PIPELINE_STATE_STREAM_DESC f_sd{sizeof(f_stream), &f_stream};
        void* f_pso = nullptr;
        if (FAILED(VtblCall<CreateStreamPsoFn>(dev_raw, 0x2B0)(dev_raw, &f_sd, xsx::d3d::kIidID3D12PipelineState, &f_pso)) || !f_pso) {
            std::fprintf(stderr, "[FAIL] PKT-25 Float MRT clamp PSO creation failed\n");
            return false;
        }

        D3D12_HEAP_PROPERTIES f_hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES f_hp_up{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES f_hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC rt_f_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0u, 4u, 4u, 1u, 1u,
                                      DXGI_FORMAT_R32G32B32A32_FLOAT, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                                      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        D3D12_CLEAR_VALUE f_clear{};
        f_clear.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        f_clear.Color[0] = 1.0f; f_clear.Color[1] = 2.0f; f_clear.Color[2] = 3.0f; f_clear.Color[3] = 4.0f;
        using FCreateCommFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                               const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                               const D3D12_CLEAR_VALUE*, REFIID, void**);
        using FCreateHeapFn = HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
        using FGetCpuStartFn = std::uint64_t(WINAPI*)(void*);
        using FCreateRtvFn = void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t);
        void* rt_f = nullptr;
        VtblCall<FCreateCommFn>(dev_raw, 0xD8)(dev_raw, &f_hp_def, D3D12_HEAP_FLAG_NONE, &rt_f_desc,
                                               D3D12_RESOURCE_STATE_RENDER_TARGET, &f_clear, xsx::d3d::kIidID3D12Resource, &rt_f);

        D3D12_DESCRIPTOR_HEAP_DESC f_rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        void* f_rtv_heap = nullptr;
        VtblCall<FCreateHeapFn>(dev_raw, 0x70)(dev_raw, &f_rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &f_rtv_heap);
        const D3D12_CPU_DESCRIPTOR_HANDLE f_rtv_h{static_cast<SIZE_T>(VtblCall<FGetCpuStartFn>(f_rtv_heap, 0x48)(f_rtv_heap))};
        VtblCall<FCreateRtvFn>(dev_raw, 0xA0)(dev_raw, rt_f, nullptr, static_cast<std::uint64_t>(f_rtv_h.ptr));

        struct FVert { float p[4]; };
        const FVert f_verts[3] = {{{-1.0f, 1.0f, 0.5f, 1.0f}}, {{3.0f, 1.0f, 0.5f, 1.0f}}, {{-1.0f, -3.0f, 0.5f, 1.0f}}};
        D3D12_RESOURCE_DESC vb_f_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, sizeof(f_verts), 1u, 1u, 1u,
                                      DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        auto f_vb_title = xsx::test::CreateTitleBuffer(dev_raw, diag, D3D12_HEAP_TYPE_UPLOAD, vb_f_desc.Width, vb_f_desc.Flags,
                                                       D3D12_RESOURCE_STATE_GENERIC_READ);
        ID3D12Resource* f_vb = f_vb_title.native;
        void* vb_map = nullptr;
        f_vb->Map(0u, nullptr, &vb_map);
        std::memcpy(vb_map, f_verts, sizeof(f_verts));
        f_vb->Unmap(0u, nullptr);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT f_fp{};
        UINT64 f_rb_bytes = 0ULL;
        nat_dev->GetCopyableFootprints(&rt_f_desc, 0u, 1u, 0ULL, &f_fp, nullptr, nullptr, &f_rb_bytes);
        D3D12_RESOURCE_DESC rb_f_desc = vb_f_desc;
        rb_f_desc.Width = f_rb_bytes;
        ID3D12Resource* f_rb = nullptr;
        nat_dev->CreateCommittedResource(&f_hp_rb, D3D12_HEAP_FLAG_NONE, &rb_f_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&f_rb));

        ID3D12CommandAllocator* f_alloc = nullptr;
        VtblCall<CreateAllocFn>(dev_raw, 0x48)(dev_raw, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&f_alloc));
        void* f_cl = nullptr;
        VtblCall<CreateClFn>(dev_raw, 0x60)(dev_raw, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, f_alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &f_cl);

        using SetGRsFn = void(WINAPI*)(void*, ID3D12RootSignature*);
        using SetVpFn = void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*);
        using SetScFn = void(WINAPI*)(void*, UINT, const D3D12_RECT*);
        using SetTopoFn = void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY);
        using SetPipelineFn = void(WINAPI*)(void*, void*);
        using RelObjFn = ULONG(WINAPI*)(void*);
        const D3D12_VIEWPORT f_vp{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
        const D3D12_RECT f_sc{0, 0, 4, 4};
        VtblCall<SetPipelineFn>(f_cl, 0xC8)(f_cl, f_pso);
        VtblCall<SetGRsFn>(f_cl, 0x110)(f_cl, f_rs);
        VtblCall<SetVpFn>(f_cl, 0xA8)(f_cl, 1u, &f_vp);
        VtblCall<SetScFn>(f_cl, 0xB0)(f_cl, 1u, &f_sc);
        VtblCall<SetTopoFn>(f_cl, 0xA0)(f_cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        VtblCall<ClearRtvFn>(f_cl, 0x1A0)(f_cl, f_rtv_h, f_clear.Color, 0u, nullptr);
        VtblCall<SetRtFn>(f_cl, 0x190)(f_cl, 1u, &f_rtv_h, TRUE, nullptr);
        const D3D12_VERTEX_BUFFER_VIEW f_vbv{f_vb_title.va, sizeof(f_verts), sizeof(FVert)};
        VtblCall<SetVbFn>(f_cl, 0x180)(f_cl, 0u, 1u, &f_vbv);
        VtblCall<DrawFn>(f_cl, 0x60)(f_cl, 3u, 1u, 0u, 0u);
        D3D12_RESOURCE_BARRIER f_bar{};
        f_bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        f_bar.Transition = {static_cast<ID3D12Resource*>(rt_f), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        VtblCall<BarrierFn>(f_cl, 0xD0)(f_cl, 1u, &f_bar);
        D3D12_TEXTURE_COPY_LOCATION f_dst{f_rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        f_dst.PlacedFootprint = f_fp;
        D3D12_TEXTURE_COPY_LOCATION f_src{static_cast<ID3D12Resource*>(rt_f), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        VtblCall<CopyTexFn>(f_cl, 0x80)(f_cl, &f_dst, 0u, 0u, 0u, &f_src, nullptr);
        VtblCall<CloseFn>(f_cl, 0x48)(f_cl);
        void* f_lists[1] = {f_cl};
        VtblCall<ExecFn>(q_raw, 0x50)(q_raw, 1u, f_lists);
        ID3D12Fence* f_fence = nullptr;
        nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f_fence));
        VtblCall<SigFn>(q_raw, 0x80)(q_raw, f_fence, 1ULL);
        HANDLE f_ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (f_fence->GetCompletedValue() < 1ULL) {
            f_fence->SetEventOnCompletion(1ULL, f_ev);
            WaitForSingleObject(f_ev, 5000);
        }
        if (f_ev) CloseHandle(f_ev);

        const std::uint8_t* f_px_bytes = nullptr;
        f_rb->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&f_px_bytes)));
        const float* f_px = reinterpret_cast<const float*>(f_px_bytes);
        if (!f_px || std::isnan(f_px[0]) || f_px[0] != 0.0f || f_px[1] != 65024.0f || f_px[2] != -65024.0f || f_px[3] != 65024.0f) {
            std::fprintf(stderr, "[FAIL] PKT-25 Float MRT clamp mismatch: got=(%.1f, %.1f, %.1f, %.1f) want=(0, 65024, -65024, 65024)\n",
                         f_px ? f_px[0] : -1.0f, f_px ? f_px[1] : -1.0f, f_px ? f_px[2] : -1.0f, f_px ? f_px[3] : -1.0f);
            f_rb->Unmap(0u, nullptr);
            return false;
        }
        f_rb->Unmap(0u, nullptr);
        std::printf("[PASS] PKT-25 Float MRT color-export clamp verified on RTX 4080: qNaN->%.1f, +-100k->%.0f/%.0f, +Inf->%.0f\n",
                    f_px[0], f_px[1], f_px[2], f_px[3]);

        f_fence->Release();
        VtblCall<RelObjFn>(f_cl, 0x10)(f_cl);
        f_alloc->Release();
        f_rb->Release();
        xsx::test::ReleaseTitleBuffer(f_vb_title);
        VtblCall<RelObjFn>(f_rtv_heap, 0x10)(f_rtv_heap);
        VtblCall<RelObjFn>(rt_f, 0x10)(rt_f);
        VtblCall<RelObjFn>(f_pso, 0x10)(f_pso);
        f_rs->Release();
    }

    // 7. Pixelweiser Golden-Image-Abgleich (4.096 Farb- + 4.096 Tiefenpixel) gegen CPU-Referenzrasterizer
    const std::uint8_t* rb_bytes = nullptr;
    rb_buf->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&rb_bytes)));

    std::uint32_t bad_color_px = 0u;
    std::uint32_t bad_depth_px = 0u;
    int max_rgba_diff = 0;
    float max_depth_diff = 0.0f;

    const std::uint8_t exp_g_gather = QuantizeUnorm8ThroughFp16Rtz(204.0f / 255.0f); // 204
    const std::uint8_t exp_b_mip2 = QuantizeUnorm8ThroughFp16Rtz(1.0f);              // 255 (Mip 2 Blau!)
    const std::uint8_t exp_a_flat = QuantizeUnorm8ThroughFp16Rtz(0.625f);            // 159 (Flat Provoking Vertex 0!)

    for (std::uint32_t y = 0u; y < 64u; ++y) {
        const auto* c_row = rb_bytes + y * 256u;
        const auto* d_row = reinterpret_cast<const float*>(
            rb_bytes + rb_ds_dst.PlacedFootprint.Offset + y * rb_ds_dst.PlacedFootprint.Footprint.RowPitch);
        for (std::uint32_t x = 0u; x < 64u; ++x) {
            const std::uint8_t* px = c_row + x * 4u;
            const float gpu_d = d_row[x];

            std::uint8_t ref_rgba[4]{};
            float ref_d = 1.0f;
            if (x < 8u && y < 8u) {
                // Durch v_cmpx_le_u32 + exp ... vm verworfener 8x8-Block -> Clear-Werte muessen unveraendert bleiben!
                ref_rgba[0] = 32u;
                ref_rgba[1] = 64u;
                ref_rgba[2] = 96u;
                ref_rgba[3] = 255u;
                ref_d = 1.0f;
            } else {
                const float u_norm = (static_cast<float>(x) + 0.5f) / 64.0f;
                const float v_norm = (static_cast<float>(y) + 0.5f) / 64.0f;
                ref_rgba[0] = QuantizeUnorm8ThroughFp16Rtz(u_norm);
                ref_rgba[1] = exp_g_gather;
                ref_rgba[2] = exp_b_mip2;
                ref_rgba[3] = exp_a_flat;
                ref_d = 0.25f + 0.5f * v_norm;
            }

            int px_err = 0;
            for (int c = 0; c < 4; ++c) {
                const int df = std::abs(static_cast<int>(px[c]) - static_cast<int>(ref_rgba[c]));
                if (df > px_err) px_err = df;
            }
            if (px_err > max_rgba_diff) max_rgba_diff = px_err;
            if (px_err > 2) {
                if (bad_color_px < 4u) {
                    std::fprintf(stderr, "[FAIL] PKT-18 color mismatch at (%u,%u): GPU=(%u,%u,%u,%u) CPU=(%u,%u,%u,%u)\n",
                                 x, y, px[0], px[1], px[2], px[3], ref_rgba[0], ref_rgba[1], ref_rgba[2], ref_rgba[3]);
                }
                ++bad_color_px;
            }

            const float d_err = std::fabs(gpu_d - ref_d);
            if (d_err > max_depth_diff) max_depth_diff = d_err;
            if (d_err > 1e-4f) {
                if (bad_depth_px < 4u) {
                    std::fprintf(stderr, "[FAIL] PKT-18 depth mismatch at (%u,%u): GPU=%.6f CPU=%.6f\n",
                                 x, y, gpu_d, ref_d);
                }
                ++bad_depth_px;
            }
        }
    }
    if (mesh_pso) {
        std::uint32_t covered = 0;
        std::uint32_t mismatches = 0;
        for (UINT y = 0; y < 64; ++y) {
            for (UINT x = 0; x < 64; ++x) {
                const auto* p = rb_bytes + mesh_readback_offset + y * 256u + x * 4u;
                // Linear interpolation of 0.5 lands on the R8 rounding boundary.
                const bool colored = (p[0] == 127u || p[0] == 128u) && p[1] == 64u && p[2] == 255u && p[3] == 255u;
                const bool clear = p[0] == 32u && p[1] == 64u && p[2] == 96u && p[3] == 255u;
                covered += colored;
                const bool in_box = x >= 16u && x < 48u && y >= 16u && y < 48u;
                if (!colored && !clear) ++mismatches;
                else if ((!in_box || x != y) && colored != (in_box && x < y)) ++mismatches;
            }
        }
        if (mismatches || (covered != 496u && covered != 528u)) {
            const auto* inner = rb_bytes + mesh_readback_offset + 36u * 256u + 20u * 4u;
            const auto* outer = rb_bytes + mesh_readback_offset;
            std::fprintf(stderr, "[FAIL] Mesh golden: colored=%u, mismatches=%u, inside=%u/%u/%u/%u, outside=%u/%u/%u/%u\n",
                         covered, mismatches, inner[0], inner[1], inner[2], inner[3], outer[0], outer[1], outer[2], outer[3]);
            bad_color_px += mismatches + 1;
        } else {
            std::printf("[PASS] Scarlett mesh group produced %u correctly colored pixels on a 64x64 target\n", covered);
        }
        VtblCall<RelFn>(mesh_pso, 0x10)(mesh_pso);
    }
    if (half_pso) {
        unsigned mismatches = 0;
        for (unsigned y = 0; y < 64; ++y) {
            for (unsigned x = 0; x < 64; ++x) {
                const float b = (x + 0.5f) / 128.0f, c = (y + 0.5f) / 128.0f;
                const float weight = 1.0f - b - c + b / 2.0f + c / 4.0f;
                const float i = b / (2.0f * weight), j = c / (4.0f * weight);
                const float p1 = 0.125f + 0.75f * i;
                const float expected[] = {p1 + 0.25f * j, 0.5f - 0.5f * i + 0.25f * j, p1, 1.0f};
                const auto* pixel = rb_bytes + half_readback_offset + 256u * y + 4u * x;
                for (unsigned ch = 0; ch < 4; ++ch)
                    if (std::abs(static_cast<int>(pixel[ch]) - static_cast<int>(std::lround(255 * expected[ch]))) > 1) ++mismatches;
            }
        }
        if (mismatches) {
            const auto* p = rb_bytes + half_readback_offset + 256u * 32 + 4u * 32;
            std::fprintf(stderr, "[FAIL] FP16 varying gradient: %u mismatching channels, center RGBA=%u/%u/%u/%u\n",
                         mismatches, p[0], p[1], p[2], p[3]);
        }
        else std::printf("[PASS] FP16 interpolation: 4096 perspective-correct pixels, including partial P1 and both P2 halves\n");
        bad_color_px += mismatches;
        VtblCall<RelFn>(half_pso, 0x10)(half_pso);
    }
    rb_buf->Unmap(0, nullptr);

    VtblCall<RelFn>(gfx_pso, 0x10)(gfx_pso);
    VtblCall<RelFn>(cl_raw, 0x10)(cl_raw);
    VtblCall<RelFn>(q_raw, 0x10)(q_raw);
    VtblCall<RelFn>(rtv_heap, 0x10)(rtv_heap);
    VtblCall<RelFn>(dsv_heap, 0x10)(dsv_heap);
    srv_heap->Release();
    rb_buf->Release();
    VtblCall<RelFn>(ds_tex, 0x10)(ds_tex);
    VtblCall<RelFn>(rt, 0x10)(rt);
    xsx::test::ReleaseTitleBuffer(up_title);
    mip_tex->Release();
    rs->Release();
    alloc->Release();
    if (diag) diag->Release();
    VtblCall<RelFn>(dev_raw, 0x10)(dev_raw);

    if (bad_color_px != 0u || bad_depth_px != 0u) {
        std::fprintf(stderr, "[FAIL] PKT-18 Golden-Image failed: bad_color=%u/4096 (max_diff=%d), bad_depth=%u/4096 (max_diff=%.6f)\n",
                     bad_color_px, max_rgba_diff, bad_depth_px, max_depth_diff);
        return false;
    }

    std::printf("[PASS] PKT-18 Scarlett FSSM VS->PS Golden-Image (4096/4096 RGBA + 4096/4096 Depth, Mip2 Sample in divergent CF, Gather4_o, packed ISG1/OSG1, flat p0, mrtz & vm discard: max_rgba_diff=%d, max_depth_diff=%.6f)\n",
                max_rgba_diff, max_depth_diff);
    return true;
}

} // namespace xsx::shader
