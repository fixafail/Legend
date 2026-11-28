#include "d3d12_xs_pkt20_tests.h"

#include "common/telemetry.h"
#include "shader/dxbc_container.h"
#include "shader/scarlett_root_abi.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

extern "C" {
BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t, std::uintptr_t*, std::uintptr_t*);
void* WINAPI XMemMapPhysicalPages(void*, std::uintptr_t, const std::uintptr_t*);
BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t, const std::uintptr_t*);
void WINAPI XMemFree(void*, std::uint64_t);
HRESULT WINAPI D3D12XboxCreateDevice(
    void*, const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**);
HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
}

namespace xsx::shader {

namespace {

template <typename T>
T Vtbl(void* obj, std::size_t byte_off) {
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vt[byte_off / sizeof(void*)]);
}

template <typename Inner, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
struct alignas(void*) StreamSub {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Inner inner{};
};

inline std::uint32_t BitsF32(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

constexpr std::uint32_t EncSop1(std::uint32_t op, std::uint32_t sd, std::uint32_t s0) {
    return (0x17Du << 23) | ((sd & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSopp(std::uint32_t op, std::int16_t simm) {
    return (0x17Fu << 23) | ((op & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncVop1(std::uint32_t op, std::uint32_t vd, std::uint32_t s0) {
    return (0x3Fu << 25) | ((vd & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVop2(std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) {
    return ((op & 0x3Fu) << 25) | ((vd & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVintrp(std::uint32_t vd, std::uint32_t op, std::uint32_t attr, std::uint32_t chan, std::uint32_t vsrc) {
    return (0x32u << 26) | ((vd & 0xFFu) << 18) | ((op & 0x3u) << 16) |
           ((attr & 0x3Fu) << 10) | ((chan & 0x3u) << 8) | (vsrc & 0xFFu);
}
constexpr std::uint32_t EncGlobal0(std::uint32_t op, std::int16_t ioff = 0) {
    return (0x37u << 26) | ((op & 0x7Fu) << 18) | (2u << 14) | (static_cast<std::uint16_t>(ioff) & 0x1FFFu);
}
constexpr std::uint32_t EncGlobal1(std::uint8_t vaddr, std::uint8_t saddr, std::uint8_t vdata_or_vdst, bool is_load) {
    return is_load ? ((static_cast<std::uint32_t>(vdata_or_vdst) << 24) |
                      ((static_cast<std::uint32_t>(saddr) & 0x7Fu) << 16) | vaddr)
                   : (((static_cast<std::uint32_t>(saddr) & 0x7Fu) << 16) |
                      (static_cast<std::uint32_t>(vdata_or_vdst) << 8) | vaddr);
}

constexpr std::uint32_t EncMimg0(std::uint32_t op, std::uint8_t dmask, std::uint8_t dim = 1u) {
    return (0x3Cu << 26) | ((op & 0x7Fu) << 18) | ((static_cast<std::uint32_t>(dmask) & 0xFu) << 8) |
           ((static_cast<std::uint32_t>(dim) & 7u) << 3);
}
constexpr std::uint32_t EncMimg1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4 = 0u, std::uint8_t ssamp_div4 = 0u) {
    return (static_cast<std::uint32_t>(ssamp_div4 & 0x1Fu) << 21) |
           (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}
constexpr std::uint32_t EncMubuf0(std::uint32_t op, bool offen) {
    return (0x38u << 26) | ((op & 0x7Fu) << 18) | (offen ? (1u << 12) : 0u);
}
constexpr std::uint32_t EncMubuf1(std::uint8_t vaddr, std::uint8_t vdata) {
    return (128u << 24) | (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}
constexpr std::uint32_t EncExp0(std::uint8_t target, std::uint8_t en, bool done) {
    return (0x3Eu << 26) | (done ? (1u << 11) : 0u) |
           ((static_cast<std::uint32_t>(target) & 0x3Fu) << 4) | (en & 0xFu);
}
constexpr std::uint32_t EncExp1(std::uint8_t v0, std::uint8_t v1, std::uint8_t v2, std::uint8_t v3) {
    return (static_cast<std::uint32_t>(v3) << 24) | (static_cast<std::uint32_t>(v2) << 16) |
           (static_cast<std::uint32_t>(v1) << 8) | v0;
}

void PushU16(std::vector<std::uint8_t>& b, std::uint16_t v) {
    const std::size_t o = b.size();
    b.resize(o + 2u);
    std::memcpy(b.data() + o, &v, 2u);
}
void PushU32(std::vector<std::uint8_t>& b, std::uint32_t v) {
    const std::size_t o = b.size();
    b.resize(o + 4u);
    std::memcpy(b.data() + o, &v, 4u);
}
void PushU64(std::vector<std::uint8_t>& b, std::uint64_t v) {
    const std::size_t o = b.size();
    b.resize(o + 8u);
    std::memcpy(b.data() + o, &v, 8u);
}

std::vector<std::uint8_t> CompressStoredZlib(const std::vector<std::uint8_t>& raw) {
    std::vector<std::uint8_t> out;
    out.reserve(raw.size() + 16u);
    out.push_back(0x78u);
    out.push_back(0x01u);
    std::size_t pos = 0u;
    while (pos < raw.size() || raw.empty()) {
        const std::size_t rem = raw.size() - pos;
        const auto blk = static_cast<std::uint16_t>((std::min<std::size_t>)(rem, 65535u));
        const bool last = (pos + blk >= raw.size());
        out.push_back(last ? 0x01u : 0x00u);
        PushU16(out, blk);
        PushU16(out, static_cast<std::uint16_t>(~blk));
        if (blk > 0u) out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                                 raw.begin() + static_cast<std::ptrdiff_t>(pos + blk));
        pos += blk;
        if (last) break;
    }
    std::uint32_t s1 = 1u, s2 = 0u;
    for (std::uint8_t c : raw) {
        s1 = (s1 + c) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    const std::uint32_t adler = (s2 << 16) | s1;
    out.push_back(static_cast<std::uint8_t>((adler >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((adler >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((adler >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(adler & 0xFFu));
    return out;
}

struct PsvResSpec {
    std::uint32_t res_type;
    std::uint32_t space;
    std::uint32_t lower;
    std::uint32_t upper;
    std::uint32_t res_kind;
};

struct MetaEntry {
    std::uint32_t kind;
    std::uint32_t f1;
    std::uint32_t f2;
    std::uint32_t f3;
    std::uint32_t f4;
};

// Baut einen authentischen DXBC -> DXIL(XDAT) -> XBCH (Zlib) -> FSSM Container inkl. debug_entry_name!
std::vector<std::uint8_t> BuildXdatFssmDxbcWithName(ShaderStage stage,
                                                    const std::string& entry_name,
                                                    const std::vector<SignatureElement>& ins,
                                                    const std::vector<SignatureElement>& outs,
                                                    const std::vector<PsvResSpec>& psv_res,
                                                    const std::vector<MetaEntry>& metas,
                                                    const std::vector<std::uint32_t>& isa_words,
                                                    std::uint32_t spi_ps_input_addr = 0x00000010u) {
    auto build_sgn1 = [](const std::vector<SignatureElement>& elems) {
        std::vector<std::uint8_t> c;
        PushU32(c, static_cast<std::uint32_t>(elems.size()));
        PushU32(c, 8u);
        const std::size_t str_base = 8u + elems.size() * 32u;
        std::vector<std::uint32_t> noffs(elems.size());
        std::vector<std::uint8_t> strs;
        for (std::size_t i = 0u; i < elems.size(); ++i) {
            noffs[i] = static_cast<std::uint32_t>(str_base + strs.size());
            strs.insert(strs.end(), elems[i].semantic_name.begin(), elems[i].semantic_name.end());
            strs.push_back(0u);
        }
        for (std::size_t i = 0u; i < elems.size(); ++i) {
            const auto& e = elems[i];
            PushU32(c, e.stream);
            PushU32(c, noffs[i]);
            PushU32(c, e.semantic_index);
            PushU32(c, e.system_value);
            PushU32(c, e.component_type);
            PushU32(c, e.register_index);
            PushU32(c, static_cast<std::uint32_t>(e.mask) | (static_cast<std::uint32_t>(e.rw_mask) << 8));
            PushU32(c, 0u);
        }
        while ((strs.size() & 3u) != 0u) strs.push_back(0u);
        c.insert(c.end(), strs.begin(), strs.end());
        return c;
    };

    std::vector<std::uint8_t> psv;
    {
        PushU32(psv, 0x34u);
        const std::size_t h0 = psv.size();
        psv.resize(h0 + 0x34u, 0u);
        psv[h0 + 24u] = static_cast<std::uint8_t>(stage);
        psv[h0 + 0x1Cu] = static_cast<std::uint8_t>(ins.size());
        psv[h0 + 0x1Du] = static_cast<std::uint8_t>(outs.size());
        if (stage == ShaderStage::Compute) {
            const std::uint32_t one = 1u;
            std::memcpy(psv.data() + h0 + 0x24u, &one, 4u);
            std::memcpy(psv.data() + h0 + 0x28u, &one, 4u);
            std::memcpy(psv.data() + h0 + 0x2Cu, &one, 4u);
        }
        PushU32(psv, static_cast<std::uint32_t>(psv_res.size()));
        if (!psv_res.empty()) {
            PushU32(psv, 24u);
            for (const auto& r : psv_res) {
                PushU32(psv, r.res_type);
                PushU32(psv, r.space);
                PushU32(psv, r.lower);
                PushU32(psv, r.upper);
                PushU32(psv, r.res_kind);
                PushU32(psv, 0u);
            }
        }
        PushU32(psv, 4u);
        PushU32(psv, 0u);
        PushU32(psv, 1u);
        PushU32(psv, 0u);
        if (!ins.empty() || !outs.empty()) {
            PushU32(psv, 16u);
            for (const auto& in_el : ins) {
                std::uint8_t se[16]{};
                se[8] = 1u;
                se[11] = (in_el.system_value == 1u) ? 3u : 0u;
                se[12] = static_cast<std::uint8_t>(in_el.component_type);
                se[13] = (in_el.interp_mode != 0u) ? in_el.interp_mode : 2u;
                psv.insert(psv.end(), se, se + 16u);
            }
            for (const auto& out_el : outs) {
                std::uint8_t se[16]{};
                se[8] = 1u;
                se[11] = (out_el.system_value == 1u) ? 3u : 0u;
                se[12] = static_cast<std::uint8_t>(out_el.component_type);
                se[13] = (out_el.interp_mode != 0u) ? out_el.interp_mode : 2u;
                psv.insert(psv.end(), se, se + 16u);
            }
        }
    }

    constexpr std::uint64_t kInv = 0xDEADBEEFDEADBEEFULL;
    std::int32_t active_slot = 0;
    if (stage == ShaderStage::Pixel) active_slot = 5;
    else if (stage == ShaderStage::Compute) active_slot = 11;

    std::vector<std::uint8_t> fssm(0x280u, 0u);
    std::memcpy(fssm.data(), "FSSM", 4u);
    for (int i = 0; i < 12; ++i) {
        std::memcpy(fssm.data() + 0x18u + static_cast<std::size_t>(i) * 8u, &kInv, 8u);
    }
    const std::uint64_t sh = 0xB0ULL;
    std::memcpy(fssm.data() + 0x18u + static_cast<std::size_t>(active_slot) * 8u, &sh, 8u);

    const std::uint64_t meta_off = fssm.size() - 0x10ULL;
    for (const auto& m : metas) {
        PushU32(fssm, m.kind);
        PushU32(fssm, m.f1);
        PushU32(fssm, m.f2);
        PushU32(fssm, m.f3);
        PushU32(fssm, m.f4);
    }

    std::uint64_t str_off = kInv;
    if (!entry_name.empty()) {
        str_off = fssm.size() - 0x10ULL;
        fssm.resize(fssm.size() + 18u, 0u);
        PushU16(fssm, static_cast<std::uint16_t>(entry_name.size()));
        fssm.insert(fssm.end(), entry_name.begin(), entry_name.end());
        fssm.push_back(0u);
        while ((fssm.size() & 3u) != 0u) fssm.push_back(0u);
    }

    const std::uint64_t code_off = fssm.size() - 0x10ULL;
    PushU32(fssm, 0xD5801234u);
    PushU32(fssm, 0x03FE0001u);
    PushU32(fssm, 0x20261124u);
    PushU32(fssm, 0xD5805678u);
    PushU32(fssm, 0x03FF0002u);
    PushU32(fssm, 0x12345678u);
    for (std::uint32_t w : isa_words) PushU32(fssm, w);
    while (fssm.size() - (0x10ULL + code_off) < 32u) PushU32(fssm, 0xBF9F0000u);
    const std::uint64_t code_sz = fssm.size() - (0x10ULL + code_off);

    const auto mcnt = static_cast<std::uint32_t>(metas.size());
    const std::uint32_t rcnt = 0u;
    const auto fssm_total = static_cast<std::uint32_t>(fssm.size());
    const std::uint32_t fssm_ver = 0x101u;
    const std::uint32_t stage_flags = 0u;
    std::memcpy(fssm.data() + 0x04u, &fssm_ver, 4u);
    std::memcpy(fssm.data() + 0x08u, &fssm_total, 4u);
    std::memcpy(fssm.data() + sh + 0x10u, &code_off, 8u);
    std::memcpy(fssm.data() + sh + 0x18u, &code_sz, 8u);
    std::memcpy(fssm.data() + sh + 0x24u, &stage_flags, 4u);
    std::memcpy(fssm.data() + sh + 0x38u, metas.empty() ? &kInv : &meta_off, 8u);
    std::memcpy(fssm.data() + sh + 0x40u, &kInv, 8u);
    std::memcpy(fssm.data() + sh + 0x48u, &mcnt, 4u);
    std::memcpy(fssm.data() + sh + 0x4Cu, &rcnt, 4u);
    std::memcpy(fssm.data() + sh + 0x70u, &str_off, 8u);

    if (active_slot == 5) {
        std::vector<std::uint32_t> non_pos_regs;
        for (const auto& in_el : ins) {
            if (in_el.system_value == 0u) non_pos_regs.push_back(in_el.register_index);
        }
        const auto attr_cnt = static_cast<std::uint32_t>(non_pos_regs.size());
        std::memcpy(fssm.data() + sh + 0x188u, &attr_cnt, 4u);
        for (std::size_t a = 0u; a < non_pos_regs.size() && a < 32u; ++a) {
            const std::uint32_t w0 = (non_pos_regs[a] & 0xFFu) << 8;
            std::memcpy(fssm.data() + sh + 0x88u + a * 8u, &w0, 4u);
        }
        std::memcpy(fssm.data() + sh + 0x194u, &spi_ps_input_addr, 4u);
        std::memcpy(fssm.data() + sh + 0x198u, &spi_ps_input_addr, 4u);
    }

    const auto z = CompressStoredZlib(fssm);
    std::vector<std::uint8_t> xbch(24u + z.size(), 0u);
    std::memcpy(xbch.data(), "XBCH", 4u);
    const std::uint64_t comp_sz = z.size();
    const std::uint64_t uncomp_sz = fssm.size();
    std::memcpy(xbch.data() + 8u, &comp_sz, 8u);
    std::memcpy(xbch.data() + 16u, &uncomp_sz, 8u);
    std::memcpy(xbch.data() + 24u, z.data(), z.size());
    while ((xbch.size() & 3u) != 0u) xbch.push_back(0u);

    std::vector<std::uint8_t> dxil(48u + xbch.size(), 0u);
    std::uint16_t ver_type = 0u;
    if (stage == ShaderStage::Vertex) ver_type = 1u;
    else if (stage == ShaderStage::Compute) ver_type = 5u;
    const std::uint32_t prog_hdr = (static_cast<std::uint32_t>(ver_type) << 16) | 0x60u;
    const std::uint32_t bc_off = 16u, xdat_cnt = 1u, xdat_type = 0x0Du, xdat_off = 48u;
    const auto xdat_sz = static_cast<std::uint32_t>(xbch.size());
    const auto dw_len = static_cast<std::uint32_t>(dxil.size() / 4u);
    std::memcpy(dxil.data() + 0u, &prog_hdr, 4u);
    std::memcpy(dxil.data() + 4u, &dw_len, 4u);
    std::memcpy(dxil.data() + 8u, "DXIL", 4u);
    std::memcpy(dxil.data() + 20u, &bc_off, 4u);
    std::memcpy(dxil.data() + 24u, "XDAT", 4u);
    std::memcpy(dxil.data() + 28u, &xdat_cnt, 4u);
    std::memcpy(dxil.data() + 36u, &xdat_type, 4u);
    std::memcpy(dxil.data() + 40u, &xdat_off, 4u);
    std::memcpy(dxil.data() + 44u, &xdat_sz, 4u);
    std::memcpy(dxil.data() + 48u, xbch.data(), xbch.size());

    const auto isg1 = build_sgn1(ins);
    const auto osg1 = build_sgn1(outs);

    std::vector<std::uint8_t> dxbc;
    dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
    dxbc.resize(20u, 0u);
    PushU32(dxbc, 1u);
    PushU32(dxbc, 0u);
    PushU32(dxbc, 4u);
    const std::size_t tbl_pos = dxbc.size();
    dxbc.resize(tbl_pos + 16u, 0u);

    auto add_chunk = [&](std::size_t idx, const char* fourcc, const std::vector<std::uint8_t>& body) {
        const auto off = static_cast<std::uint32_t>(dxbc.size());
        std::memcpy(dxbc.data() + tbl_pos + idx * 4u, &off, 4u);
        dxbc.insert(dxbc.end(), fourcc, fourcc + 4u);
        PushU32(dxbc, static_cast<std::uint32_t>(body.size()));
        dxbc.insert(dxbc.end(), body.begin(), body.end());
    };
    add_chunk(0u, "ISG1", isg1);
    add_chunk(1u, "OSG1", osg1);
    add_chunk(2u, "PSV0", psv);
    add_chunk(3u, "DXIL", dxil);

    const auto total_sz = static_cast<std::uint32_t>(dxbc.size());
    std::memcpy(dxbc.data() + 24u, &total_sz, 4u);
    return dxbc;
}

bool WaitQueueIdle(ID3D12Device* nat_dev, void* q_raw) {
    ID3D12Fence* f = nullptr;
    if (FAILED(nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&f))) || !f) return false;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const HRESULT hr = Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(q_raw, 0x80)(q_raw, f, 1ULL);
    if (SUCCEEDED(hr) && f->GetCompletedValue() < 1ULL && ev) {
        f->SetEventOnCompletion(1ULL, ev);
        WaitForSingleObject(ev, 5000u);
    }
    if (ev) CloseHandle(ev);
    f->Release();
    return SUCCEEDED(hr);
}

} // namespace

bool TestPkt20AllowlistRectListAndUnmap(const std::filesystem::path& bin_dir) {
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev_raw)) || !dev_raw) {
        std::fprintf(stderr, "[FAIL] PKT-20: D3D12XboxCreateDevice failed\n");
        return false;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev_raw, 0x00)(
        dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag ? diag->GetNativeDevice() : nullptr;
    if (!diag || !nat_dev) {
        std::fprintf(stderr, "[FAIL] PKT-20: IXsxD3D12Diagnostics unavailable\n");
        return false;
    }
    diag->SetAllowGameRootSignatures(false);
    diag->SetPsoAllowlistStage(1);

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    void* q_raw = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    void* cl_raw = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev_raw, 0x40)(
        dev_raw, &qd, xsx::d3d::kIidID3D12CommandQueue, &q_raw);
    Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev_raw, 0x48)(
        dev_raw, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**)>(dev_raw, 0x60)(
        dev_raw, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl_raw);

    // Game RootSignature (Root Param 0 = RootSRV t0, Root Param 1 = DescriptorTable t1, Static Sampler s0)
    D3D12_DESCRIPTOR_RANGE1 srv_rng{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 1u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u};
    D3D12_ROOT_PARAMETER1 rps[3]{};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rps[0].Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[1].DescriptorTable = {1u, &srv_rng};
    rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rps[2].Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    rps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_STATIC_SAMPLER_DESC ss{};
    ss.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    ss.MaxAnisotropy = 1u;
    ss.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    ss.MaxLOD = D3D12_FLOAT32_MAX;
    ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1 = {3u, rps, 1u, &ss, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ID3DBlob* rs_blob = nullptr;
    D3D12SerializeVersionedRootSignature(&vrs, &rs_blob, nullptr);
    void* game_rs = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev_raw, 0x80)(
        dev_raw, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &game_rs);
    rs_blob->Release();

    // =========================================================================
    // Test 3 vorab: Dev_CreateCommandSignature mit Xbox-Argumenttyp 105 (stride=12)
    // =========================================================================
    D3D12_INDIRECT_ARGUMENT_DESC xbox_arg{};
    xbox_arg.Type = static_cast<D3D12_INDIRECT_ARGUMENT_TYPE>(105);
    D3D12_COMMAND_SIGNATURE_DESC csig_desc{12u, 1u, &xbox_arg, 0u};
    ID3D12CommandSignature* cmd_sig = nullptr;
    const HRESULT hr_csig = Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, void*, REFIID, void**)>(
        dev_raw, 0x148)(dev_raw, &csig_desc, game_rs, __uuidof(ID3D12CommandSignature), reinterpret_cast<void**>(&cmd_sig));
    if (FAILED(hr_csig) || !cmd_sig) {
        std::fprintf(stderr, "[FAIL] PKT-20: CreateCommandSignature type=105 failed hr=0x%08lX\n",
                     static_cast<unsigned long>(hr_csig));
        return false;
    }
    cmd_sig->Release();
    std::printf("[PASS] PKT-20: Dev_CreateCommandSignature pre-translated Xbox indirect type 105 (hr=S_OK)\n");

    // =========================================================================
    // Test 1a: DI_PT_RECTLIST (0x11) mit VB + CullMode=BACK + affine UV + flat v_interp_mov_f32
    // =========================================================================
    // VS Inputs: reg 0 = POSITION0 (v4..v7), reg 1 = TEXCOORD0 (v8..v9), reg 2 = TEXCOORD1 (v12)
    // VS Outputs: pos0 = v4..v7, param0 (TEXCOORD0) = v8..v9, param1 (TEXCOORD1) = v12
    const std::vector<std::uint32_t> rect_vs_isa = {
        EncSop1(0x21u, 4u, 4u),                              // s_swappc_b64 s[4:5], s[4:5] (Fetch-Shader laedt ISG1 -> v4..v12)
        EncExp0(12u, 0xFu, false), EncExp1(4u, 5u, 6u, 7u),  // exp pos0, v4, v5, v6, v7
        EncExp0(32u, 0x3u, false), EncExp1(8u, 9u, 0u, 0u),  // exp param0, v8, v9, off, off
        EncExp0(33u, 0x1u, true),  EncExp1(12u, 0u, 0u, 0u), // exp param1, v12, off, off, off, done
        EncSopp(1u, 0)
    };
    // PS: PERSP_CENTER (0x0002) -> v0=i, v1=j.
    //     v2 = v_interp_p1_f32(v0, attr0.x), v2 = v_interp_p2_f32(v1, attr0.x) -> u
    //     v3 = v_interp_p1_f32(v0, attr0.y), v3 = v_interp_p2_f32(v1, attr0.y) -> v
    //     v4 = v_interp_mov_f32(p0, attr1.x) -> flat Provoking-Vertex v[0]!
    //     v5 = 1.0f; exp mrt0, v2, v3, v4, v5, done
    const std::vector<std::uint32_t> rect_ps_isa = {
        EncVintrp(2u, 0u, 0u, 0u, 0u), // v_interp_p1_f32 v2, v0, attr0.x
        EncVintrp(2u, 1u, 0u, 0u, 1u), // v_interp_p2_f32 v2, v1, attr0.x
        EncVintrp(3u, 0u, 0u, 1u, 0u), // v_interp_p1_f32 v3, v0, attr0.y
        EncVintrp(3u, 1u, 0u, 1u, 1u), // v_interp_p2_f32 v3, v1, attr0.y
        EncVintrp(4u, 2u, 1u, 0u, 2u), // v_interp_mov_f32 v4, p0 (vsrc=2), attr1.x
        EncVop1(1u, 5u, 242u),         // v_mov_b32 v5, 1.0f
        EncExp0(0u, 0xFu, true), EncExp1(2u, 3u, 4u, 5u),
        EncSopp(1u, 0)
    };

    const std::vector<SignatureElement> rect_vs_in = {
        {"POSITION", 0, 0, 3, 0, 0xF, 0xF, 0},
        {"TEXCOORD", 0, 0, 3, 1, 0x3, 0x3, 0},
        {"TEXCOORD", 1, 0, 3, 2, 0x1, 0x1, 0},
    };
    const std::vector<SignatureElement> rect_vs_out = {
        {"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 2},
        {"TEXCOORD", 0, 0, 3, 1, 0x3, 0x3, 2},
        {"TEXCOORD", 1, 0, 3, 2, 0x1, 0x1, 1},
    };
    const std::vector<SignatureElement> rect_ps_in = {
        {"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 2},
        {"TEXCOORD", 0, 0, 3, 1, 0x3, 0x3, 2},
        {"TEXCOORD", 1, 0, 3, 2, 0x1, 0x1, 1}, // interp_mode = 1 (Constant / nointerpolation)
    };
    const std::vector<SignatureElement> rect_ps_out = {
        {"SV_Target", 0, 64, 3, 0, 0xF, 0xF, 0},
    };

    const auto rect_vs_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Vertex, "VS_Blit_RectOracle", rect_vs_in, rect_vs_out, {}, {}, rect_vs_isa);
    const auto rect_ps_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Pixel, "PS_BlitUISDRToBackbuffer_RectOracle", rect_ps_in, rect_ps_out, {}, {}, rect_ps_isa, 0x00000002u);

    struct RectVert {
        float pos[4];
        float uv[2];
        float flat_val;
        float pad;
    };

    D3D12_INPUT_ELEMENT_DESC il_elems[3] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 24, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    };

    // Authentischer RAGE +0x2B0 Stream INKLUSIVE leerem GS-Subobject und Stack-InputLayout (Lebensdauer-Test!)
    void* rect_pso = nullptr;
    {
        std::string transient_sem0 = "POSITION";
        std::string transient_sem1 = "TEXCOORD";
        il_elems[0].SemanticName = transient_sem0.c_str();
        il_elems[1].SemanticName = transient_sem1.c_str();
        il_elems[2].SemanticName = transient_sem1.c_str();

        struct RageRectStream {
            StreamSub<void*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
            StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
            StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS> empty_gs;
            StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
            StreamSub<D3D12_INPUT_LAYOUT_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT> il;
            StreamSub<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> rast;
            StreamSub<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
            StreamSub<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
        } st{};
        st.rs.inner = game_rs;
        st.vs.inner = {rect_vs_dxbc.data(), rect_vs_dxbc.size()};
        st.empty_gs.inner = {nullptr, 0u};
        st.ps.inner = {rect_ps_dxbc.data(), rect_ps_dxbc.size()};
        st.il.inner = {il_elems, 3u};
        st.rast.inner = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, 0,
                         D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
        st.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        st.rtvs.inner.NumRenderTargets = 1u;
        st.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;

        D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof(st), &st};
        const HRESULT hr_p = Vtbl<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(
            dev_raw, 0x2B0)(dev_raw, &sd, xsx::d3d::kIidID3D12PipelineState, &rect_pso);
        if (FAILED(hr_p) || !rect_pso) {
            std::fprintf(stderr, "[FAIL] PKT-20: Dev2_CreatePipelineState for RectList failed\n");
            return false;
        }
        // Zerstöre Stack-Strings absichtlich vor Lazy-Materialisierung, um OwnedInputLayout zu beweisen!
        transient_sem0.assign("XXXXXXXX");
        transient_sem1.assign("YYYYYYYY");
    }

    // 32x32 RGBA8 RenderTarget + Readback Buffer
    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC rt_desc{};
    rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_desc.Width = 32;
    rt_desc.Height = 32;
    rt_desc.DepthOrArraySize = 1;
    rt_desc.MipLevels = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc = {1, 0};
    rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* rt = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev_raw, 0xD8)(
        dev_raw, &hp_def, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        xsx::d3d::kIidID3D12Resource, &rt);

    D3D12_RESOURCE_DESC rb_desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 32ULL * 256ULL, 1, 1, 1, DXGI_FORMAT_UNKNOWN,
                                {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    ID3D12Resource* rt_rb = nullptr;
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rb_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                     nullptr, IID_PPV_ARGS(&rt_rb));

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    void* rtv_heap = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev_raw, 0x70)(
        dev_raw, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{
        static_cast<SIZE_T>(Vtbl<std::uint64_t(WINAPI*)(void*)>(rtv_heap, 0x48)(rtv_heap))};
    Vtbl<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev_raw, 0xA0)(
        dev_raw, rt, nullptr, static_cast<std::uint64_t>(rtv_h.ptr));

    // Rechteck x=[8..24), y=[8..24) auf 32x32 Viewport -> NDC x in [-0.5, +0.5], y in [+0.5, -0.5]
    // Clockwise Ecken im Bildschirmraum: TL=(-0.5,+0.5), TR=(+0.5,+0.5), BL=(-0.5,-0.5)
    const RectVert c_tl{{-0.5f, +0.5f, 0.5f, 1.0f}, {0.0f, 0.0f}, 0.0f, 0.0f};
    const RectVert c_tr{{+0.5f, +0.5f, 0.5f, 1.0f}, {1.0f, 0.0f}, 0.0f, 0.0f};
    const RectVert c_bl{{-0.5f, -0.5f, 0.5f, 1.0f}, {0.0f, 1.0f}, 0.0f, 0.0f};

    // Alle 3 zyklischen CW-Permutationen (gemeinsamer rechter Winkel bei v[0], v[1] bzw. v[2]):
    const RectVert perms[3][3] = {
        {c_tl, c_tr, c_bl}, // k = 0 (TL)
        {c_bl, c_tl, c_tr}, // k = 1 (TL)
        {c_tr, c_bl, c_tl}, // k = 2 (TL)
    };

    const std::uint64_t topo_approx_before = xsx::GlobalTelemetry().workaround_topology_approx.load();

    for (int p = 0; p < 3; ++p) {
        RectVert vb_cpu[3] = {perms[p][0], perms[p][1], perms[p][2]};
        // v[0] Provoking-Vertex bekommt flat_val = 0.75f (191), v[1]/v[2] = 0.10f (25)
        vb_cpu[0].flat_val = 0.75f;
        vb_cpu[1].flat_val = 0.10f;
        vb_cpu[2].flat_val = 0.10f;

        alloc->Reset();
        Vtbl<HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*)>(cl_raw, 0x50)(cl_raw, alloc, nullptr);
        const float zero_rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        Vtbl<void(WINAPI*)(void*, std::uint64_t, const FLOAT[4], UINT, const D3D12_RECT*)>(cl_raw, 0x1A0)(
            cl_raw, static_cast<std::uint64_t>(rtv_h.ptr), zero_rgba, 0u, nullptr);
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0xC8)(cl_raw, rect_pso);
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0x110)(cl_raw, game_rs);
        // Xbox DI_PT_RECTLIST = 0x11! Uebergabe von vb_cpu als unregistrierter UMA-CPU-Pointer prueft zugleich StageTransient!
        Vtbl<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl_raw, 0xA0)(
            cl_raw, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(0x11u));
        D3D12_VERTEX_BUFFER_VIEW vbv{reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(vb_cpu), sizeof(vb_cpu), sizeof(RectVert)};
        Vtbl<void(WINAPI*)(void*, UINT, UINT, const D3D12_VERTEX_BUFFER_VIEW*)>(cl_raw, 0x180)(cl_raw, 0u, 1u, &vbv);
        D3D12_VIEWPORT vp{0.0f, 0.0f, 32.0f, 32.0f, 0.0f, 1.0f};
        D3D12_RECT sc{0, 0, 32, 32};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl_raw, 0xA8)(cl_raw, 1u, &vp);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl_raw, 0xB0)(cl_raw, 1u, &sc);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(
            cl_raw, 0x190)(cl_raw, 1u, &rtv_h, FALSE, nullptr);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl_raw, 0x60)(cl_raw, 3u, 1u, 0u, 0u);

        D3D12_TEXTURE_COPY_LOCATION dst_loc{rt_rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
        dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1, 256};
        D3D12_TEXTURE_COPY_LOCATION src_loc{static_cast<ID3D12Resource*>(rt), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                           const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl_raw, 0x80)(
            cl_raw, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
        Vtbl<HRESULT(WINAPI*)(void*)>(cl_raw, 0x48)(cl_raw);
        void* lists[1] = {cl_raw};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q_raw, 0x50)(q_raw, 1u, lists);
        WaitQueueIdle(nat_dev, q_raw);

        const std::uint8_t* mapped = nullptr;
        rt_rb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)));
        int inside_covered = 0;
        int outside_nonzero = 0;
        int flat_mismatches = 0;
        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 32; ++x) {
                const std::uint8_t* px = mapped + y * 256 + x * 4;
                const bool in_rect = (x >= 8 && x < 24 && y >= 8 && y < 24);
                if (in_rect) {
                    if (px[3] == 255u) ++inside_covered;
                    if (std::abs(static_cast<int>(px[2]) - 191) > 2) ++flat_mismatches;
                } else if ((px[0] | px[1] | px[2] | px[3]) != 0u) {
                    ++outside_nonzero;
                }
            }
        }
        // Rekonstruierte 4. Ecke (x=23, y=23) hat u = 15.5/16 (~247), v = 15.5/16 (~247), flat = 191
        const std::uint8_t br_r = mapped[23 * 256 + 23 * 4 + 0];
        const std::uint8_t br_g = mapped[23 * 256 + 23 * 4 + 1];
        const std::uint8_t br_b = mapped[23 * 256 + 23 * 4 + 2];
        rt_rb->Unmap(0, nullptr);

        if (inside_covered != 256 || outside_nonzero != 0 || flat_mismatches != 0 ||
            std::abs(static_cast<int>(br_r) - 247) > 2 || std::abs(static_cast<int>(br_g) - 247) > 2) {
            std::fprintf(stderr,
                         "[FAIL] PKT-20 RectList perm=%d: inside=%d/256 outside=%d flat_err=%d corner23=(%u,%u,%u)\n",
                         p, inside_covered, outside_nonzero, flat_mismatches, br_r, br_g, br_b);
            return false;
        }
    }

    const std::uint64_t topo_approx_after = xsx::GlobalTelemetry().workaround_topology_approx.load();
    if (topo_approx_after != topo_approx_before) {
        std::fprintf(stderr, "[FAIL] PKT-20: DI_PT_RECTLIST incremented workaround_topology_approx (%llu -> %llu)\n",
                     static_cast<unsigned long long>(topo_approx_before),
                     static_cast<unsigned long long>(topo_approx_after));
        return false;
    }

    // =========================================================================
    // Test 1b: VS_Clear-Stil (prozedurales SV_VertexID + RootSRV ohne VertexBuffer!)
    // =========================================================================
    // VS: v0 = SV_VertexID; v1 = v0 << 4 (16B pro float4); global_load_dwordx4 v[4:7], v1, s[4:5]; exp pos0
    const std::vector<std::uint32_t> clear_vs_isa = {
        EncVop2(26u, 1u, 0u, 132u),                        // v_lshlrev_b32 v1, 4, v0
        EncGlobal0(14u, 0), EncGlobal1(1u, 4u, 4u, true),  // global_load_dwordx4 v[4:7], v1, s[4:5] (op=14)
        EncExp0(12u, 0xFu, true), EncExp1(4u, 5u, 6u, 7u), // exp pos0, v4, v5, v6, v7, done
        EncSopp(1u, 0)
    };
    const std::vector<std::uint32_t> clear_ps_isa = {
        EncVop1(1u, 0u, 255u), BitsF32(0.20f),
        EncVop1(1u, 1u, 255u), BitsF32(0.80f),
        EncVop1(1u, 2u, 255u), BitsF32(0.40f),
        EncVop1(1u, 3u, 242u),
        EncExp0(0u, 0xFu, true), EncExp1(0u, 1u, 2u, 3u),
        EncSopp(1u, 0)
    };
    const std::vector<SignatureElement> clear_vs_in = {{"SV_VertexID", 0, 6, 1, 0, 1, 1, 0}};
    const std::vector<SignatureElement> clear_vs_out = {{"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 2}};
    const std::vector<PsvResSpec> clear_vs_res = {{4u, 0u, 0u, 0u, 11u}};           // SrvRaw t0
    const std::vector<MetaEntry> clear_vs_meta = {{1u, 0u, 2u, 0u, (0u << 8) | 4u}}; // RootSRV root_idx=0 -> s[4:5]

    const auto clear_vs_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Vertex, "VS_Clear_f05fef9c_Wrapped", clear_vs_in, clear_vs_out, clear_vs_res, clear_vs_meta, clear_vs_isa);
    const auto clear_ps_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Pixel, "ps_linear_write_oracle", clear_vs_out, rect_ps_out, {}, {}, clear_ps_isa);

    struct SimpleGfxStream {
        StreamSub<void*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
        StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        StreamSub<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
        StreamSub<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
    } clr_st{};
    clr_st.rs.inner = game_rs;
    clr_st.vs.inner = {clear_vs_dxbc.data(), clear_vs_dxbc.size()};
    clr_st.ps.inner = {clear_ps_dxbc.data(), clear_ps_dxbc.size()};
    clr_st.topo.inner = static_cast<D3D12_PRIMITIVE_TOPOLOGY_TYPE>(0); // Testet zugleich UNDEFINED->TRIANGLE Sanitize!
    clr_st.rtvs.inner.NumRenderTargets = 1u;
    clr_st.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;

    D3D12_PIPELINE_STATE_STREAM_DESC clr_sd{sizeof(clr_st), &clr_st};
    void* clear_pso = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(
        dev_raw, 0x2B0)(dev_raw, &clr_sd, xsx::d3d::kIidID3D12PipelineState, &clear_pso);

    alignas(16) const float clear_corners[12] = {
        -0.5f, +0.5f, 0.0f, 1.0f,
        +0.5f, +0.5f, 0.0f, 1.0f,
        -0.5f, -0.5f, 0.0f, 1.0f,
    };
    alloc->Reset();
    Vtbl<HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*)>(cl_raw, 0x50)(cl_raw, alloc, clear_pso);
    const float zero_rgba[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    Vtbl<void(WINAPI*)(void*, std::uint64_t, const FLOAT[4], UINT, const D3D12_RECT*)>(cl_raw, 0x1A0)(
        cl_raw, static_cast<std::uint64_t>(rtv_h.ptr), zero_rgba, 0u, nullptr);
    Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0x110)(cl_raw, game_rs);
    const auto set_root_srv = Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl_raw, 0x160);
    wchar_t compare[4]{};
    const bool mapped_root = GetEnvironmentVariableW(L"XSX_MAPPED_ROOT_SRV", compare, 4) == 1 && compare[0] == L'1';
    void* mapped_pso = nullptr;
    std::uintptr_t pfns[2]{}, pages = 2;
    void* aperture = nullptr;
    if (mapped_root) {
        auto far_isa = clear_vs_isa;
        far_isa.insert(far_isa.begin() + 1, {EncVop2(37u, 1u, 1u, 255u), 65536u});
        const auto far_shader = BuildXdatFssmDxbcWithName(ShaderStage::Vertex, "VS_Clear_MappedSpan",
            clear_vs_in, clear_vs_out, clear_vs_res, clear_vs_meta, far_isa);
        auto far_stream = clr_st;
        far_stream.vs.inner = {far_shader.data(), far_shader.size()};
        D3D12_PIPELINE_STATE_STREAM_DESC far_sd{sizeof(far_stream), &far_stream};
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(
                dev_raw, 0x2B0)(dev_raw, &far_sd, xsx::d3d::kIidID3D12PipelineState, &mapped_pso)) || !mapped_pso)
            return false;
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0xC8)(cl_raw, mapped_pso);
        if (!XMemAllocatePhysicalPages(0, &pages, pfns) || pages != 2) return false;
        aperture = XMemMapPhysicalPages(nullptr, pages, pfns);
        if (!aperture) return false;
        auto* begin = static_cast<std::uint8_t*>(aperture);
        std::memset(begin, 0, 2 * 65536);
        set_root_srv(cl_raw, 0, reinterpret_cast<UINT64>(begin + 128));
        std::memcpy(begin + 144 + 65536, clear_corners, sizeof(clear_corners));
        set_root_srv(cl_raw, 0, reinterpret_cast<UINT64>(begin + 128));
        // Same two pages, new binding address, identical bytes.
        set_root_srv(cl_raw, 0, reinterpret_cast<UINT64>(begin + 144));
    } else {
        set_root_srv(cl_raw, 0, reinterpret_cast<UINT64>(clear_corners));
    }
    Vtbl<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl_raw, 0xA0)(
        cl_raw, static_cast<D3D12_PRIMITIVE_TOPOLOGY>(0x11u));
    D3D12_VIEWPORT vp{0.0f, 0.0f, 32.0f, 32.0f, 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, 32, 32};
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl_raw, 0xA8)(cl_raw, 1u, &vp);
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl_raw, 0xB0)(cl_raw, 1u, &sc);
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(
        cl_raw, 0x190)(cl_raw, 1u, &rtv_h, FALSE, nullptr);
    Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl_raw, 0x60)(cl_raw, 3u, 1u, 0u, 0u);

    D3D12_TEXTURE_COPY_LOCATION dst_loc{rt_rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 32, 32, 1, 256};
    D3D12_TEXTURE_COPY_LOCATION src_loc{static_cast<ID3D12Resource*>(rt), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                       const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl_raw, 0x80)(
        cl_raw, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
    Vtbl<HRESULT(WINAPI*)(void*)>(cl_raw, 0x48)(cl_raw);
    void* lists[1] = {cl_raw};
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q_raw, 0x50)(q_raw, 1u, lists);
    WaitQueueIdle(nat_dev, q_raw);

    {
        const std::uint8_t* mapped = nullptr;
        rt_rb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)));
        int covered = 0;
        for (int y = 8; y < 24; ++y) {
            for (int x = 8; x < 24; ++x) {
                if (mapped[y * 256 + x * 4 + 1] >= 200u) ++covered;
            }
        }
        rt_rb->Unmap(0, nullptr);
        if (covered != 256) {
            std::fprintf(stderr, "[FAIL] PKT-20 VS_Clear SV_VertexID+RootSRV RectList covered=%d/256\n", covered);
            return false;
        }
    }
    if (aperture) {
        Vtbl<ULONG(WINAPI*)(void*)>(mapped_pso, 0x10)(mapped_pso);
        XMemFree(aperture, 0);
        if (!XMemFreePhysicalPages(pages, pfns)) return false;
        std::printf("[PASS] mapped root SRV reads changed vertex bytes across 64 KiB, 256/256 pixels\n");
    }
    std::printf("[PASS] PKT-20: DI_PT_RECTLIST (0x11) gs_6_6 expander verified (3 corner perms, flat v0=191, SV_VertexID RootSRV 256/256 px, topo_approx=0)\n");

    // =========================================================================
    // Test 2: XboxResource::Map / Unmap GPU-Upload auf DEFAULT-Textur + BMP-Capture
    // =========================================================================
    D3D12_RESOURCE_DESC tex_desc{};
    tex_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex_desc.Width = 16;
    tex_desc.Height = 16;
    tex_desc.DepthOrArraySize = 1;
    tex_desc.MipLevels = 1;
    tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    tex_desc.SampleDesc = {1, 0};
    void* def_tex = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev_raw, 0xD8)(
        dev_raw, &hp_def, D3D12_HEAP_FLAG_NONE, &tex_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
        xsx::d3d::kIidID3D12Resource, &def_tex);

    std::uint8_t* tex_cpu = nullptr;
    const HRESULT hr_map = Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(def_tex, 0x40)(
        def_tex, 0u, nullptr, reinterpret_cast<void**>(&tex_cpu));
    if (FAILED(hr_map) || !tex_cpu) {
        std::fprintf(stderr, "[FAIL] PKT-20: XboxResource::Map on DEFAULT texture failed\n");
        return false;
    }
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            std::uint8_t* p = tex_cpu + (y * 16 + x) * 4;
            p[0] = static_cast<std::uint8_t>(20 + x * 10);
            p[1] = static_cast<std::uint8_t>(40 + y * 10);
            p[2] = 180u;
            p[3] = 255u;
        }
    }
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(def_tex, 0x48)(def_tex, 0u, nullptr);

    const auto bmp_path = (bin_dir / "pkt20_unmap_test.bmp").string();
    std::uint64_t non_black = 0ULL;
    const HRESULT hr_bmp = diag->CaptureTextureToBmp(def_tex, bmp_path.c_str(), &non_black);
    std::uint16_t bmp_magic = 0u;
    std::uint8_t bmp_px0[3]{};
    {
        std::ifstream ifs(bmp_path, std::ios::binary);
        ifs.read(reinterpret_cast<char*>(&bmp_magic), 2);
        // Bottom-Up Zeile (h-1 = y=0 -> letzte Zeile in BMP): Offset = 54 + 15 * 48
        ifs.seekg(54 + 15 * 48, std::ios::beg);
        ifs.read(reinterpret_cast<char*>(bmp_px0), 3);
    }
    std::error_code ec;
    std::filesystem::remove(bmp_path, ec);
    // Pixel (0,0) = R=20, G=40, B=180 -> BGR im BMP = {180, 40, 20}
    if (FAILED(hr_bmp) || non_black != 256ULL || bmp_magic != 0x4D42u ||
        bmp_px0[0] != 180u || bmp_px0[1] != 40u || bmp_px0[2] != 20u) {
        std::fprintf(stderr, "[FAIL] PKT-20: Unmap upload + BMP capture mismatch hr=0x%08lX non_black=%llu bgr=(%u,%u,%u)\n",
                     static_cast<unsigned long>(hr_bmp), static_cast<unsigned long long>(non_black),
                     bmp_px0[0], bmp_px0[1], bmp_px0[2]);
        return false;
    }
    std::printf("[PASS] PKT-20: XboxResource::Map/Unmap GPU upload on DEFAULT texture & 24-bit BMP capture verified (256/256 px)\n");

    // =========================================================================
    // Test 4: Stufenweise PSO-Allowlist (Stage 0 -> Stage 1 -> Stage 2 -> Stage 3)
    // =========================================================================
    // Compute PSO (Stage 2): schreibt 0xCAFE1234 in RootUAV u0 (s[4:5])
    const std::vector<std::uint32_t> stg2_cs_isa = {
        EncVop1(1u, 1u, 128u),                                // v1 = 0
        EncVop1(1u, 2u, 255u), 0xCAFE1234u,                   // v2 = 0xCAFE1234
        EncGlobal0(28u, 0), EncGlobal1(1u, 4u, 2u, false),    // global_store_dword v1, v2, s[4:5]
        EncSopp(1u, 0)
    };
    const std::vector<PsvResSpec> stg2_cs_res = {{7u, 0u, 0u, 0u, 11u}};           // UavRaw u0
    const std::vector<MetaEntry> stg2_cs_meta = {{2u, 0u, 2u, 0u, (2u << 8) | 4u}}; // RootUAV reg=0, root_idx=2 -> s[4:5]
    const auto stg2_cs_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Compute, "CS_LightCull_Stage2Test", {}, {}, stg2_cs_res, stg2_cs_meta, stg2_cs_isa);

    D3D12_COMPUTE_PIPELINE_STATE_DESC stg2_cd{};
    stg2_cd.pRootSignature = static_cast<ID3D12RootSignature*>(game_rs);
    stg2_cd.CS = {stg2_cs_dxbc.data(), stg2_cs_dxbc.size()};
    void* stg2_pso = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(dev_raw, 0x58)(
        dev_raw, &stg2_cd, xsx::d3d::kIidID3D12PipelineState, &stg2_pso);

    // Scene3D PSO (Stage 3)
    const auto stg3_vs_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Vertex, "VS_DeferredCity_Stage3Test", clear_vs_in, clear_vs_out, clear_vs_res, clear_vs_meta, clear_vs_isa);
    const auto stg3_ps_dxbc = BuildXdatFssmDxbcWithName(
        ShaderStage::Pixel, "PS_DeferredCity_Stage3Test", clear_vs_out, rect_ps_out, {}, {}, clear_ps_isa);
    SimpleGfxStream stg3_st = clr_st;
    stg3_st.vs.inner = {stg3_vs_dxbc.data(), stg3_vs_dxbc.size()};
    stg3_st.ps.inner = {stg3_ps_dxbc.data(), stg3_ps_dxbc.size()};
    stg3_st.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    D3D12_PIPELINE_STATE_STREAM_DESC stg3_sd{sizeof(stg3_st), &stg3_st};
    void* stg3_pso = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(
        dev_raw, 0x2B0)(dev_raw, &stg3_sd, xsx::d3d::kIidID3D12PipelineState, &stg3_pso);

    D3D12_RESOURCE_DESC uav_rd = rb_desc;
    uav_rd.Width = 256;
    uav_rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* cs_uav = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev_raw, 0xD8)(
        dev_raw, &hp_def, D3D12_HEAP_FLAG_NONE, &uav_rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
        xsx::d3d::kIidID3D12Resource, &cs_uav);
    const auto cs_uav_va = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(cs_uav, 0x58)(cs_uav);

    auto run_all_three = [&](int stage, std::uint64_t& out_draws, std::uint64_t& out_disps) {
        diag->SetPsoAllowlistStage(stage);
        const auto d0 = xsx::GlobalTelemetry().draws_executed.load();
        const auto c0 = xsx::GlobalTelemetry().dispatches_executed.load();

        alloc->Reset();
        Vtbl<HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*)>(cl_raw, 0x50)(cl_raw, alloc, nullptr);
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0x110)(cl_raw, game_rs);
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0x108)(cl_raw, game_rs);
        Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl_raw, 0x160)(
            cl_raw, 0u, reinterpret_cast<D3D12_GPU_VIRTUAL_ADDRESS>(clear_corners));
        Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl_raw, 0x168)(cl_raw, 2u, cs_uav_va);
        Vtbl<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl_raw, 0xA0)(cl_raw, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl_raw, 0xA8)(cl_raw, 1u, &vp);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl_raw, 0xB0)(cl_raw, 1u, &sc);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(
            cl_raw, 0x190)(cl_raw, 1u, &rtv_h, FALSE, nullptr);

        // 1. Stage 1 PSO
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0xC8)(cl_raw, clear_pso);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl_raw, 0x60)(cl_raw, 3u, 1u, 0u, 0u);
        // 2. Stage 2 PSO
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0xC8)(cl_raw, stg2_pso);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(cl_raw, 0x70)(cl_raw, 1u, 1u, 1u);
        // 3. Stage 3 PSO
        Vtbl<void(WINAPI*)(void*, void*)>(cl_raw, 0xC8)(cl_raw, stg3_pso);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl_raw, 0x60)(cl_raw, 3u, 1u, 0u, 0u);

        if (stage >= 2) {
            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl_raw, 0x78)(
                cl_raw, rt_rb, 0ULL, cs_uav, 0ULL, 16ULL);
        }
        Vtbl<HRESULT(WINAPI*)(void*)>(cl_raw, 0x48)(cl_raw);
        void* ls[1] = {cl_raw};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q_raw, 0x50)(q_raw, 1u, ls);
        WaitQueueIdle(nat_dev, q_raw);

        out_draws = xsx::GlobalTelemetry().draws_executed.load() - d0;
        out_disps = xsx::GlobalTelemetry().dispatches_executed.load() - c0;
    };

    std::uint64_t d_s0 = 0, c_s0 = 0, d_s1 = 0, c_s1 = 0, d_s2 = 0, c_s2 = 0, d_s3 = 0, c_s3 = 0;
    run_all_three(0, d_s0, c_s0);
    run_all_three(1, d_s1, c_s1);
    run_all_three(2, d_s2, c_s2);
    std::uint32_t cs_word = 0u;
    {
        const std::uint8_t* m = nullptr;
        rt_rb->Map(0, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&m)));
        if (m) std::memcpy(&cs_word, m, 4u);
        rt_rb->Unmap(0, nullptr);
    }
    run_all_three(3, d_s3, c_s3);
    diag->SetPsoAllowlistStage(-1);

    using RelFn = ULONG(WINAPI*)(void*);
    Vtbl<RelFn>(cs_uav, 0x10)(cs_uav);
    Vtbl<RelFn>(stg3_pso, 0x10)(stg3_pso);
    Vtbl<RelFn>(stg2_pso, 0x10)(stg2_pso);
    Vtbl<RelFn>(def_tex, 0x10)(def_tex);
    Vtbl<RelFn>(clear_pso, 0x10)(clear_pso);
    Vtbl<RelFn>(rect_pso, 0x10)(rect_pso);
    Vtbl<RelFn>(rtv_heap, 0x10)(rtv_heap);
    rt_rb->Release();
    Vtbl<RelFn>(rt, 0x10)(rt);
    Vtbl<RelFn>(game_rs, 0x10)(game_rs);
    Vtbl<RelFn>(cl_raw, 0x10)(cl_raw);
    Vtbl<RelFn>(q_raw, 0x10)(q_raw);
    alloc->Release();
    diag->Release();
    Vtbl<RelFn>(dev_raw, 0x10)(dev_raw);

    if (d_s0 != 0 || c_s0 != 0 || d_s1 != 1 || c_s1 != 0 ||
        d_s2 != 1 || c_s2 != 1 || cs_word != 0xCAFE1234u ||
        d_s3 != 2 || c_s3 != 1) {
        std::fprintf(stderr,
                     "[FAIL] PKT-20 staged allowlist mismatch: S0=(%llu,%llu) S1=(%llu,%llu) S2=(%llu,%llu cs=0x%08X) S3=(%llu,%llu)\n",
                     static_cast<unsigned long long>(d_s0), static_cast<unsigned long long>(c_s0),
                     static_cast<unsigned long long>(d_s1), static_cast<unsigned long long>(c_s1),
                     static_cast<unsigned long long>(d_s2), static_cast<unsigned long long>(c_s2), cs_word,
                     static_cast<unsigned long long>(d_s3), static_cast<unsigned long long>(c_s3));
        return false;
    }

    std::printf("[PASS] PKT-20: Staged PSO allowlist verified on RTX 4080 (S0=0/0, S1=1/0, S2=1/1 [0x%08X], S3=2/1)\n",
                cs_word);
    return true;
}

// DEC-196: OMSetSampleMaskX with a translated guest pixel shader that writes memory. The shader adds 1
// to its pixel's counter in a root UAV (global_atomic_add). Each of the 16 quad patterns counts into its
// own 256 bytes, and a pixel the mask removes must not count. Different lanes take the quad-mask
// pipeline (_QSM2); the all-off and all-on patterns take the pipeline sample mask.
bool TestQuadMaskWritingGuestPixels() {
    const auto fail = [](const char* what) {
        std::fprintf(stderr, "[FAIL] DEC-196 %s\n", what);
        return false;
    };
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) return fail("device");
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    if (!diag) return fail("diagnostics");
    diag->SetAllowGameRootSignatures(true);
    void* queue = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    ID3D12Fence* fence = nullptr;
    D3D12_COMMAND_QUEUE_DESC qd{};
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &queue);
    Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    if (alloc)
        Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    Vtbl<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
        dev, 0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), reinterpret_cast<void**>(&fence));
    if (!queue || !cl || !fence) return fail("command objects");

    // Root SRV t0: the vertex shader's corners. Root UAV u0: the pixel counters.
    D3D12_ROOT_PARAMETER1 rps[2]{};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rps[0].Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rps[1].Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1 = {2u, rps, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ID3DBlob* rs_blob = nullptr;
    void* rs = nullptr;
    if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&vrs, &rs_blob, nullptr)) && rs_blob)
        Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
            dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), __uuidof(ID3D12RootSignature), &rs);
    if (rs_blob) rs_blob->Release();
    if (!rs) return fail("root signature");

    // VS: v1 = SV_VertexID * 16; global_load_dwordx4 v[4:7], v1, s[4:5] (root SRV); exp pos0.
    const std::vector<std::uint32_t> vs_isa = {
        EncVop2(26u, 1u, 0u, 132u),
        EncGlobal0(14u, 0), EncGlobal1(1u, 4u, 4u, true),
        EncExp0(12u, 0xFu, true), EncExp1(4u, 5u, 6u, 7u),
        EncSopp(1u, 0)
    };
    // PS (v2 = POS_X, v3 = POS_Y): counter address (y * 8 + x) * 4; global_atomic_add 1 at s[4:5] (root UAV);
    // exp mrt0 = red.
    const std::vector<std::uint32_t> ps_isa = {
        EncVop1(7u, 4u, 256u + 2u),                        // v_cvt_u32_f32 v4, v2
        EncVop1(7u, 5u, 256u + 3u),                        // v_cvt_u32_f32 v5, v3
        EncVop2(26u, 6u, 5u, 131u),                        // v_lshlrev_b32 v6, 3, v5
        EncVop2(37u, 6u, 4u, 256u + 6u),                   // v_add_nc_u32 v6, v6, v4
        EncVop2(26u, 6u, 6u, 130u),                        // v_lshlrev_b32 v6, 2, v6
        EncVop1(1u, 7u, 129u),                             // v_mov_b32 v7, 1
        EncGlobal0(50u, 0), EncGlobal1(6u, 4u, 7u, false), // global_atomic_add v6, v7, s[4:5]
        EncVop1(1u, 8u, 242u),                             // v_mov_b32 v8, 1.0
        EncVop1(1u, 9u, 128u),                             // v_mov_b32 v9, 0
        EncVop1(1u, 10u, 128u),                            // v_mov_b32 v10, 0
        EncVop1(1u, 11u, 242u),                            // v_mov_b32 v11, 1.0
        EncExp0(0u, 0xFu, true), EncExp1(8u, 9u, 10u, 11u),
        EncSopp(1u, 0)
    };
    const std::vector<SignatureElement> vs_in = {{"SV_VertexID", 0, 6, 1, 0, 1, 1, 0}};
    const std::vector<SignatureElement> position = {{"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 2}};
    const std::vector<SignatureElement> target = {{"SV_Target", 0, 64, 3, 0, 0xF, 0xF, 0}};
    const auto vs_dxbc = BuildXdatFssmDxbcWithName(ShaderStage::Vertex, "VS_QuadMaskCorners", vs_in, position,
                                                   {{4u, 0u, 0u, 0u, 11u}}, {{1u, 0u, 2u, 0u, (0u << 8) | 4u}}, vs_isa);
    const auto ps_dxbc = BuildXdatFssmDxbcWithName(ShaderStage::Pixel, "PS_QuadMaskCounter", position, target,
                                                   {{7u, 0u, 0u, 0u, 11u}}, {{2u, 0u, 2u, 0u, (1u << 8) | 4u}}, ps_isa, 0x0302u);
    struct Stream {
        StreamSub<void*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
        StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        StreamSub<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        StreamSub<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
        StreamSub<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
    } stream{};
    stream.rs.inner = rs;
    stream.vs.inner = {vs_dxbc.data(), vs_dxbc.size()};
    stream.ps.inner = {ps_dxbc.data(), ps_dxbc.size()};
    stream.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.rtvs.inner.NumRenderTargets = 1u;
    stream.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_PIPELINE_STATE_STREAM_DESC sd{sizeof(stream), &stream};
    void* pso = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(dev, 0x2B0)(
        dev, &sd, xsx::d3d::kIidID3D12PipelineState, &pso);
    if (!pso) return fail("guest pipeline");

    using CreateCommittedFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                               D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    const auto make_buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        const D3D12_HEAP_PROPERTIES heap{type};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, bytes, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
        void* res = nullptr;
        Vtbl<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, xsx::d3d::kIidID3D12Resource, &res);
        return res;
    };
    void* counters = make_buffer(D3D12_HEAP_TYPE_DEFAULT, 16u * 256u, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    void* readback = make_buffer(D3D12_HEAP_TYPE_READBACK, 16u * 256u, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    void* texture = nullptr;
    void* rtv_heap = nullptr;
    {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        const D3D12_RESOURCE_DESC desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 8, 8, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0},
                                       D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        Vtbl<CreateCommittedFn>(dev, 0xD8)(dev, &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           xsx::d3d::kIidID3D12Resource, &texture);
        const D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
    }
    if (!counters || !readback || !texture || !rtv_heap) return fail("resources");
    const std::uint64_t rtv = Vtbl<std::uint64_t(WINAPI*)(void*)>(rtv_heap, 0x48)(rtv_heap);
    Vtbl<void(WINAPI*)(void*, void*, const void*, std::uint64_t)>(dev, 0xA0)(dev, texture, nullptr, rtv);

    alignas(16) static const float corners[12] = {-1.0f, -1.0f, 0.5f, 1.0f, -1.0f, 3.0f, 0.5f, 1.0f, 3.0f, -1.0f, 0.5f, 1.0f};
    using BarrierFn = void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {static_cast<ID3D12Resource*>(counters), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    Vtbl<BarrierFn>(cl, 0xD0)(cl, 1u, &barrier);
    const auto counters_va = Vtbl<std::uint64_t(WINAPI*)(void*)>(counters, 0x58)(counters);
    const auto lane_of = [](UINT x, UINT y) { return (x & 1u) | ((y & 1u) << 1u); };
    for (UINT pattern = 0; pattern < 16u; ++pattern) {
        UINT64 mask = 0;
        for (UINT lane = 0; lane < 4u; ++lane)
            if (pattern & (1u << lane)) mask |= 0xFFFFULL << (16u * lane);
        Vtbl<void(WINAPI*)(void*, void*)>(cl, 0x110)(cl, rs);
        Vtbl<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso);
        Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x160)(cl, 0u, reinterpret_cast<UINT64>(corners));
        Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x170)(cl, 1u, counters_va + 256u * pattern);
        Vtbl<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl, 0xA0)(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const D3D12_VIEWPORT viewport{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        const D3D12_RECT scissor{0, 0, 8, 8};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl, 0xA8)(cl, 1u, &viewport);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl, 0xB0)(cl, 1u, &scissor);
        const D3D12_CPU_DESCRIPTOR_HANDLE handle{static_cast<SIZE_T>(rtv)};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(cl, 0x190)(
            cl, 1u, &handle, FALSE, nullptr);
        Vtbl<void(WINAPI*)(void*, UINT64)>(cl, 0x470)(cl, mask);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl, 0x60)(cl, 3u, 1u, 0u, 0u);
    }
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    Vtbl<BarrierFn>(cl, 0xD0)(cl, 1u, &barrier);
    Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(cl, readback, 0ULL, counters, 0ULL, 16u * 256u);
    const bool closed = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl));
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1u, &cl);
    Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(queue, 0x80)(queue, fence, 1);
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const bool finished = done && SUCCEEDED(fence->SetEventOnCompletion(1, done)) && WaitForSingleObject(done, 5000) == WAIT_OBJECT_0;
    if (done) CloseHandle(done);
    if (!closed || !finished) return fail("guest draws with memory writes did not close or complete");

    void* mapped = nullptr;
    const D3D12_RANGE all{0, 16u * 256u};
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(readback, 0x40)(readback, 0u, &all, &mapped);
    const auto* counts = static_cast<const std::uint32_t*>(mapped);
    if (!counts) return fail("counter readback");
    UINT bad = 0;
    for (UINT pattern = 0; pattern < 16u; ++pattern)
        for (UINT y = 0; y < 8u; ++y)
            for (UINT x = 0; x < 8u; ++x) {
                const UINT want = (pattern >> lane_of(x, y)) & 1u;
                const UINT got = counts[pattern * 64u + y * 8u + x];
                if (got != want && bad++ < 6u)
                    std::fprintf(stderr, "  pattern %u pixel (%u,%u) counted %u, expected %u\n", pattern, x, y, got, want);
            }
    if (bad) return fail("a guest pixel shader that writes memory counted pixels the quad mask removes");
    std::printf("[PASS] DEC-196 guest pixel shader with memory writes follows all 16 quad patterns\n");
    for (void* obj : {pso, rs, counters, readback, texture, rtv_heap, cl, alloc, queue})
        if (obj) Vtbl<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
    fence->Release();
    return true;
}

} // namespace xsx::shader
