#include "d3d12_xs_binding_oracle_tests.h"

#include "shader/dxbc_container.h"
#include "shader/scarlett_root_abi.h"
#include "shader/shader_recompiler.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
HRESULT WINAPI D3D12XboxCreateDevice(
    void*, const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**);
HRESULT WINAPI D3D12SerializeVersionedRootSignature(
    const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
void* WINAPI XMemVirtualAlloc(void* lpAddress, SIZE_T dwSize, DWORD flAllocationType,
                              DWORD dwMemAttributes, DWORD flProtect);
void WINAPI XMemFree(void* pAddress, std::uint64_t dwAllocAttributes);
}

namespace xsx::shader {

namespace {

template <typename T>
T Vtbl(void* obj, std::size_t byte_off) {
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vt[byte_off / sizeof(void*)]);
}

inline std::uint32_t BitsF32(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

// --- gfx10 Instruktions-Encoder ---
constexpr std::uint32_t EncSop2(std::uint32_t op, std::uint32_t sd, std::uint32_t s0, std::uint32_t s1) {
    return (0x2u << 30) | ((op & 0x7Fu) << 23) | ((sd & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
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
constexpr std::uint32_t EncMimg0(std::uint32_t op, std::uint8_t dmask, std::uint8_t dim = 1u) {
    return (0x3Cu << 26) | ((op & 0x7Fu) << 18) | ((static_cast<std::uint32_t>(dmask) & 0xFu) << 8) |
           ((static_cast<std::uint32_t>(dim) & 7u) << 3);
}
constexpr std::uint32_t EncMimg1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4, std::uint8_t ssamp_div4) {
    return (static_cast<std::uint32_t>(ssamp_div4 & 0x1Fu) << 21) |
           (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}
constexpr std::uint32_t EncMubuf0(std::uint32_t op, bool offen, bool idxen, std::uint16_t offset12 = 0u) {
    return (0x38u << 26) | ((op & 0x7Fu) << 18) | (idxen ? (1u << 13) : 0u) |
           (offen ? (1u << 12) : 0u) | (offset12 & 0xFFFu);
}
constexpr std::uint32_t EncMubuf1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4, std::uint8_t soffset = 128u) {
    return (static_cast<std::uint32_t>(soffset) << 24) |
           (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}
constexpr std::uint32_t EncExp0(std::uint8_t target, std::uint8_t en, bool compr, bool done) {
    return (0x3Eu << 26) | (done ? (1u << 11) : 0u) | (compr ? (1u << 10) : 0u) |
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

struct RawRsrc {
    std::uint32_t rclass;
    std::uint32_t dword_off;
    std::uint32_t reg;
    std::uint32_t stride_or_dim;
    std::uint16_t root_idx;
    std::uint8_t sgpr;
    std::uint8_t desc_dwords;
};

struct RawMeta {
    std::uint32_t kind;
    std::uint32_t f1;
    std::uint32_t f2;
    std::uint32_t f3;
    std::uint32_t f4;
};

struct PsvBindSpec {
    std::uint32_t res_type;
    std::uint32_t space;
    std::uint32_t reg;
    std::uint32_t res_kind;
};

std::vector<std::uint8_t> BuildSgn1(const std::vector<SignatureElement>& elems) {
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
        const std::uint32_t masks =
            static_cast<std::uint32_t>(e.mask) | (static_cast<std::uint32_t>(e.rw_mask) << 8);
        PushU32(c, masks);
        PushU32(c, 0u);
    }
    while ((strs.size() & 3u) != 0u) strs.push_back(0u);
    c.insert(c.end(), strs.begin(), strs.end());
    return c;
}

std::vector<std::uint8_t> BuildPsv0WithResources(ShaderStage stage,
                                                 const std::vector<SignatureElement>& ins,
                                                 const std::vector<SignatureElement>& outs,
                                                 const std::vector<PsvBindSpec>& binds,
                                                 std::uint32_t tx = 1u) {
    std::vector<std::uint8_t> p;
    PushU32(p, 0x34u); // RuntimeInfo1 Groesse (52 B)
    const std::size_t h0 = p.size();
    p.resize(h0 + 0x34u, 0u);
    p[h0 + 24u] = static_cast<std::uint8_t>(stage);
    p[h0 + 0x1Cu] = static_cast<std::uint8_t>(ins.size());
    p[h0 + 0x1Du] = static_cast<std::uint8_t>(outs.size());
    if (stage == ShaderStage::Compute) {
        std::memcpy(p.data() + h0 + 0x24u, &tx, 4u);
        const std::uint32_t one = 1u;
        std::memcpy(p.data() + h0 + 0x28u, &one, 4u);
        std::memcpy(p.data() + h0 + 0x2Cu, &one, 4u);
    }
    PushU32(p, static_cast<std::uint32_t>(binds.size()));
    if (!binds.empty()) {
        PushU32(p, 24u); // PSVResourceBindInfo1
        for (const auto& b : binds) {
            PushU32(p, b.res_type);
            PushU32(p, b.space);
            PushU32(p, b.reg);
            PushU32(p, b.reg);
            PushU32(p, b.res_kind);
            PushU32(p, 0u);
        }
    }
    PushU32(p, 4u); // StringTable = 4
    PushU32(p, 0u);
    PushU32(p, 1u); // SemanticIndexTable = 1
    PushU32(p, 0u);
    if (!ins.empty() || !outs.empty()) {
        PushU32(p, 16u);
        for (const auto& in_el : ins) {
            std::uint8_t se[16]{};
            se[8] = 1u;
            se[11] = (in_el.system_value == 1u) ? 3u : 0u;
            se[12] = static_cast<std::uint8_t>(in_el.component_type);
            se[13] = in_el.interp_mode;
            p.insert(p.end(), se, se + 16u);
        }
        for (const auto& out_el : outs) {
            std::uint8_t se[16]{};
            se[8] = 1u;
            se[12] = static_cast<std::uint8_t>(out_el.component_type);
            p.insert(p.end(), se, se + 16u);
        }
    }
    return p;
}

std::vector<std::uint8_t> BuildFssmDxbc(ShaderStage stage,
                                        std::int32_t active_slot,
                                        std::uint32_t stage_flags,
                                        const std::vector<SignatureElement>& ins,
                                        const std::vector<SignatureElement>& outs,
                                        const std::vector<PsvBindSpec>& psv_binds,
                                        const std::vector<RawRsrc>& rsrcs,
                                        const std::vector<RawMeta>& metas,
                                        const std::vector<std::uint32_t>& isa_words,
                                        std::uint32_t cs_threads_x = 1u) {
    std::vector<std::uint8_t> fssm(0x280u, 0u);
    std::memcpy(fssm.data(), "FSSM", 4u);
    for (int i = 0; i < 12; ++i) {
        const std::uint64_t inv = 0xDEADBEEFDEADBEEFULL;
        std::memcpy(fssm.data() + 0x18u + static_cast<std::size_t>(i) * 8u, &inv, 8u);
    }
    const std::uint64_t sh = 0xB0ULL;
    std::memcpy(fssm.data() + 0x18u + static_cast<std::size_t>(active_slot) * 8u, &sh, 8u);

    const std::uint64_t rsrc_off = fssm.size() - 0x10ULL;
    for (const auto& r : rsrcs) {
        PushU32(fssm, r.rclass);
        PushU32(fssm, r.dword_off);
        PushU32(fssm, r.reg);
        PushU32(fssm, r.stride_or_dim);
        const std::uint32_t pk = (static_cast<std::uint32_t>(r.root_idx) << 16) |
                                 (static_cast<std::uint32_t>(r.sgpr) << 8) | r.desc_dwords;
        PushU32(fssm, pk);
    }

    const std::uint64_t meta_off = fssm.size() - 0x10ULL;
    for (const auto& m : metas) {
        PushU32(fssm, m.kind);
        PushU32(fssm, m.f1);
        PushU32(fssm, m.f2);
        PushU32(fssm, m.f3);
        PushU32(fssm, m.f4);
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

    const std::uint64_t inv = 0xDEADBEEFDEADBEEFULL;
    const auto rcnt = static_cast<std::uint32_t>(rsrcs.size());
    const auto mcnt = static_cast<std::uint32_t>(metas.size());
    const auto fssm_total = static_cast<std::uint32_t>(fssm.size());
    const std::uint32_t fssm_ver = 0x101u;
    std::memcpy(fssm.data() + 0x04u, &fssm_ver, 4u);
    std::memcpy(fssm.data() + 0x08u, &fssm_total, 4u);
    std::memcpy(fssm.data() + sh + 0x10u, &code_off, 8u);
    std::memcpy(fssm.data() + sh + 0x18u, &code_sz, 8u);
    std::memcpy(fssm.data() + sh + 0x24u, &stage_flags, 4u);
    std::memcpy(fssm.data() + sh + 0x38u, metas.empty() ? &inv : &meta_off, 8u);
    std::memcpy(fssm.data() + sh + 0x40u, rsrcs.empty() ? &inv : &rsrc_off, 8u);
    std::memcpy(fssm.data() + sh + 0x48u, &mcnt, 4u);
    std::memcpy(fssm.data() + sh + 0x4Cu, &rcnt, 4u);
    std::memcpy(fssm.data() + sh + 0x70u, &inv, 8u);
    if (active_slot == 5) {
        const std::uint32_t spi_ena = 0x0002u;
        const std::uint32_t spi_addr = 0x0002u;
        std::memcpy(fssm.data() + sh + 0x194u, &spi_ena, 4u);
        std::memcpy(fssm.data() + sh + 0x198u, &spi_addr, 4u);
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
    const std::uint32_t bc_off = 16u;
    const std::uint32_t xdat_cnt = 1u;
    const std::uint32_t xdat_type = 0x0Du;
    const std::uint32_t xdat_off = 48u;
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

    const auto isg1 = BuildSgn1(ins);
    const auto osg1 = BuildSgn1(outs);
    const auto psv0 = BuildPsv0WithResources(stage, ins, outs, psv_binds, cs_threads_x);

    std::vector<std::uint8_t> dxbc;
    dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
    dxbc.resize(20u, 0u);
    PushU32(dxbc, 1u);
    PushU32(dxbc, 0u);
    PushU32(dxbc, 4u);
    const std::size_t tbl_pos = dxbc.size();
    dxbc.resize(tbl_pos + 16u, 0u);

    auto add_chunk = [&](std::size_t idx, const char tag[4], const std::vector<std::uint8_t>& body) {
        const auto off = static_cast<std::uint32_t>(dxbc.size());
        std::memcpy(dxbc.data() + tbl_pos + idx * 4u, &off, 4u);
        dxbc.insert(dxbc.end(), tag, tag + 4);
        PushU32(dxbc, static_cast<std::uint32_t>(body.size()));
        dxbc.insert(dxbc.end(), body.begin(), body.end());
    };
    add_chunk(0u, "ISG1", isg1);
    add_chunk(1u, "OSG1", osg1);
    add_chunk(2u, "PSV0", psv0);
    add_chunk(3u, "DXIL", dxil);
    const auto total = static_cast<std::uint32_t>(dxbc.size());
    std::memcpy(dxbc.data() + 24u, &total, 4u);
    return dxbc;
}

bool WaitQueueIdle(void* q, void* dev) {
    void* fence = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(dev, 0x120)(
            dev, 0ULL, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), &fence)) || !fence) {
        return false;
    }
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    Vtbl<HRESULT(WINAPI*)(void*, void*, UINT64)>(q, 0x80)(q, fence, 1ULL); // Xbox Queue::Signal = +0x80
    if (Vtbl<UINT64(WINAPI*)(void*)>(fence, 0x40)(fence) < 1ULL) {
        Vtbl<HRESULT(WINAPI*)(void*, UINT64, HANDLE)>(fence, 0x48)(fence, 1ULL, ev);
        WaitForSingleObject(ev, 5000u);
    }
    if (ev) CloseHandle(ev);
    Vtbl<ULONG(WINAPI*)(void*)>(fence, 0x10)(fence);
    return true;
}

struct PlacedHeapDescExt {
    D3D12_DESCRIPTOR_HEAP_DESC base;
    std::uint64_t placed_va;
    std::uint64_t placed_bytes;
};

} // namespace

bool TestPkt19DescriptorIndexAndWriteWatch() {
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS dp{};
    dp.version = 0x20004u;
    dp.graphics_command_queue_ring_sz = 0x100000u;
    dp.max_frame_events = 0x20u;

    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &dp, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        std::fprintf(stderr, "[FAIL] PKT-19: D3D12XboxCreateDevice failed\n");
        return false;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(
            dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) || !diag) {
        Vtbl<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);
        std::fprintf(stderr, "[FAIL] PKT-19: IXsxD3D12Diagnostics unavailable\n");
        return false;
    }

    struct AllowGuard {
        xsx::d3d::IXsxD3D12Diagnostics* d;
        ~AllowGuard() {
            if (d) {
                d->SetAllowGameRootSignatures(false);
                d->Release();
            }
        }
    } guard{diag};
    diag->SetAllowGameRootSignatures(true);
    diag->ResetPlacedHeapWatchTelemetry();

    // 1. Queue + CommandAllocator + CommandList
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    void* q = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
        dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &q);
    Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
    xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC xcld{0u, 0u, 0u, 0u};
    Vtbl<HRESULT(WINAPI*)(void*, const xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC*, void*, UINT, REFIID, void**)>(dev, 0x248)(
        dev, &xcld, nullptr, 0u, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
    if (!q || !alloc || !cl) {
        std::fprintf(stderr, "[FAIL] PKT-19: Failed to create queue/allocator/cmdlist\n");
        return false;
    }

    // 2. Platzierte CBV_SRV_UAV- (70.000 Slots -> Slot 68.000 > 65.535!) & 16-Byte-SAMPLER-Heaps via XMemVirtualAlloc
    const UINT cbv_incr = Vtbl<UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0x78)(
        dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    constexpr UINT kNumCbvSlots = 70000u;
    constexpr UINT kTableBaseSlot = 68000u; // > 0xFFFF (beweist Wegfall von & 0xFFFFu & WriteWatch > 8.192!)
    constexpr UINT kNumSampSlots = 64u;
    constexpr std::uint64_t kXboxSampStride = 16ULL;

    const std::size_t cbv_bytes = static_cast<std::size_t>(kNumCbvSlots) * cbv_incr;
    const std::size_t samp_bytes = static_cast<std::size_t>(kNumSampSlots) * kXboxSampStride;
    auto* cbv_mem = static_cast<std::uint8_t*>(
        XMemVirtualAlloc(nullptr, cbv_bytes, MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE));
    auto* samp_mem = static_cast<std::uint8_t*>(
        XMemVirtualAlloc(nullptr, samp_bytes, MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE));
    if (!cbv_mem || !samp_mem) {
        std::fprintf(stderr, "[FAIL] PKT-19: XMemVirtualAlloc failed for placed heaps\n");
        return false;
    }
    std::memset(cbv_mem, 0, cbv_bytes);
    std::memset(samp_mem, 0, samp_bytes);

    PlacedHeapDescExt cbv_hd{};
    cbv_hd.base.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    cbv_hd.base.NumDescriptors = kNumCbvSlots;
    cbv_hd.base.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    cbv_hd.placed_va = reinterpret_cast<std::uint64_t>(cbv_mem);
    cbv_hd.placed_bytes = cbv_bytes;

    PlacedHeapDescExt samp_hd{};
    samp_hd.base.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    samp_hd.base.NumDescriptors = kNumSampSlots;
    samp_hd.base.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    samp_hd.placed_va = reinterpret_cast<std::uint64_t>(samp_mem);
    samp_hd.placed_bytes = samp_bytes;

    void* cbv_heap = nullptr;
    void* samp_heap = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &cbv_hd.base, xsx::d3d::kIidID3D12DescriptorHeap, &cbv_heap);
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &samp_hd.base, xsx::d3d::kIidID3D12DescriptorHeap, &samp_heap);

    xsx::d3d::XsxPlacedHeapWatchTelemetry ww_init{};
    diag->GetPlacedHeapWatchTelemetry(&ww_init);
    if (!cbv_heap || !samp_heap || ww_init.write_watch_capable_heaps < 2u) {
        std::fprintf(stderr, "[FAIL] PKT-19: Placed heaps not created or MEM_WRITE_WATCH not active (%llu)\n",
                     static_cast<unsigned long long>(ww_init.write_watch_capable_heaps));
        return false;
    }

    // 3. Drei Texturen (TexA: 2x2 Rot-Gradient [0, 255], TexB: Gruen 200, TexC: Blau 220) + StructuredBuffer (Stride 16)
    auto create_tex2d = [&](UINT w, UINT h, const std::uint32_t* rgba_pixels) -> void* {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = 1u;
        rd.MipLevels = 1u;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1u;
        void* tex = nullptr;
        Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                              const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                              const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON,
            nullptr, xsx::d3d::kIidID3D12Resource, &tex);
        if (!tex) return nullptr;

        D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC up_rd{};
        up_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        up_rd.Width = 256ULL * h;
        up_rd.Height = 1u;
        up_rd.DepthOrArraySize = 1u;
        up_rd.MipLevels = 1u;
        up_rd.SampleDesc.Count = 1u;
        up_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        void* up_buf = nullptr;
        Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                              const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                              const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
            dev, &up_hp, D3D12_HEAP_FLAG_NONE, &up_rd, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, xsx::d3d::kIidID3D12Resource, &up_buf);
        std::uint8_t* mapped = nullptr;
        Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(up_buf, 0x40)(
            up_buf, 0u, nullptr, reinterpret_cast<void**>(&mapped));
        std::memset(mapped, 0, static_cast<std::size_t>(up_rd.Width));
        for (UINT y = 0u; y < h; ++y) {
            std::memcpy(mapped + y * 256u, rgba_pixels + y * w, w * 4u);
        }
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(up_buf, 0x48)(up_buf, 0u, nullptr);

        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = static_cast<ID3D12Resource*>(tex);
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst_loc.SubresourceIndex = 0u;
        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = static_cast<ID3D12Resource*>(up_buf);
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, w, h, 1u, 256u};
        Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                           const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
            cl, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        void* lists[1] = {cl};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, lists);
        WaitQueueIdle(q, dev);
        Vtbl<ULONG(WINAPI*)(void*)>(up_buf, 0x10)(up_buf);
        return tex;
    };

    // TexA: x=0 -> R=0 (0xFF000000), x=1 -> R=255 (0xFF0000FF). Bei UV=(0.5, 0.5):
    // Point-Sampler (Slot 0) -> R=255 (oder 0), Linear-Sampler (Slot 3) -> R=127..128!
    const std::uint32_t px_a[4] = {0xFF000000u, 0xFF0000FFu, 0xFF000000u, 0xFF0000FFu};
    const std::uint32_t px_b[4] = {0xFF00C800u, 0xFF00C800u, 0xFF00C800u, 0xFF00C800u}; // G = 200
    const std::uint32_t px_c[4] = {0xFFDC0000u, 0xFFDC0000u, 0xFFDC0000u, 0xFFDC0000u}; // B = 220
    void* tex_a = create_tex2d(2u, 2u, px_a);
    void* tex_b = create_tex2d(2u, 2u, px_b);
    void* tex_c = create_tex2d(2u, 2u, px_c);

    // Structured Buffer (4 Elemente a 16 Byte = 64 Byte; Element 2 bei Byte 32 hat float 0.75f = 191/255!)
    D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC sb_rd{};
    sb_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    sb_rd.Width = 256u;
    sb_rd.Height = 1u;
    sb_rd.DepthOrArraySize = 1u;
    sb_rd.MipLevels = 1u;
    sb_rd.SampleDesc.Count = 1u;
    sb_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* sbuf = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                          const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                          const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &up_hp, D3D12_HEAP_FLAG_NONE, &sb_rd, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, xsx::d3d::kIidID3D12Resource, &sbuf);
    std::uint32_t* sb_map = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(sbuf, 0x40)(
        sbuf, 0u, nullptr, reinterpret_cast<void**>(&sb_map));
    std::memset(sb_map, 0, 256u);
    sb_map[8] = BitsF32(0.75f);  // Element 2 (Byte 32 = Dword 8) -> 0.75f fuer Grafik-PS
    sb_map[0] = 42u;             // Dword 0 -> 42u fuer Compute-CS
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(sbuf, 0x48)(sbuf, 0u, nullptr);

    const std::uint64_t va_a = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(tex_a, 0x58)(tex_a);
    const std::uint64_t va_b = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(tex_b, 0x58)(tex_b);
    const std::uint64_t va_c = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(tex_c, 0x58)(tex_c);
    const std::uint64_t va_sb = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(sbuf, 0x58)(sbuf);

    // Schreibe rohe gfx10 T#/V#/S#-Deskriptoren direkt per CPU in den platzierten Speicher!
    std::uint32_t t_a[8]{}, t_b[8]{}, t_c[8]{}, v_sb[4]{}, s_pt[4]{}, s_lin[4]{};
    EncodeGfx10TSharp2D(va_a, 2u, 2u, 1u, 0u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, false, t_a);
    EncodeGfx10TSharp2D(va_b, 2u, 2u, 1u, 0u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, false, t_b);
    EncodeGfx10TSharp2D(va_c, 2u, 2u, 1u, 0u, 1u, DXGI_FORMAT_R8G8B8A8_UNORM, 0u, false, t_c);
    EncodeGfx10VSharp(va_sb, 16u, 4u, DXGI_FORMAT_UNKNOWN, false, v_sb); // StructuredBuffer Stride=16!

    D3D12_SAMPLER_DESC sd_pt{};
    sd_pt.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd_pt.AddressU = sd_pt.AddressV = sd_pt.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd_pt.MaxLOD = D3D12_FLOAT32_MAX;
    EncodeGfx10SSharp(sd_pt, s_pt);

    D3D12_SAMPLER_DESC sd_lin = sd_pt;
    sd_lin.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    EncodeGfx10SSharp(sd_lin, s_lin);

    // Slot 68000 = TexA (doff=0), Slot 68002 = StructuredBuffer (doff=16), Slot 68005 = TexB (dynamischer Offset rc1=5)
    std::memcpy(cbv_mem + (kTableBaseSlot + 0u) * cbv_incr, t_a, sizeof(t_a));
    std::memcpy(cbv_mem + (kTableBaseSlot + 2u) * cbv_incr, v_sb, sizeof(v_sb));
    std::memcpy(cbv_mem + (kTableBaseSlot + 5u) * cbv_incr, t_b, sizeof(t_b));
    // Sampler Slot 0 = POINT, Sampler Slot 3 = LINEAR (16-Byte Xbox-Stride!)
    std::memcpy(samp_mem + 0u * kXboxSampStride, s_pt, sizeof(s_pt));
    std::memcpy(samp_mem + 3u * kXboxSampStride, s_lin, sizeof(s_lin));

    // 4. Echte Spiel-RootSignature via D3D12SerializeVersionedRootSignature + Dev_CreateRootSignature (+0x80)
    //    Param 0 = DescriptorTable (SRV t0..t15, space1)
    //    Param 1 = 32BitConstants (GENAU 2 Dwords auf b500, space0 -> wuerde mit uint4[256] sofort scheitern!)
    D3D12_DESCRIPTOR_RANGE1 srv_rng{};
    srv_rng.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_rng.NumDescriptors = 16u;
    srv_rng.BaseShaderRegister = 0u;
    srv_rng.RegisterSpace = 1u;
    srv_rng.OffsetInDescriptorsFromTableStart = 0u;

    D3D12_ROOT_PARAMETER1 rparams[2]{};
    rparams[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rparams[0].DescriptorTable.NumDescriptorRanges = 1u;
    rparams[0].DescriptorTable.pDescriptorRanges = &srv_rng;
    rparams[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    rparams[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rparams[1].Constants.ShaderRegister = 500u;
    rparams[1].Constants.RegisterSpace = 0u;
    rparams[1].Constants.Num32BitValues = 2u; // Strikte 2-Dword-Grenze!
    rparams[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 2u;
    vrs.Desc_1_1.pParameters = rparams;
    vrs.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* rs_blob = nullptr;
    if (FAILED(D3D12SerializeVersionedRootSignature(&vrs, &rs_blob, nullptr)) || !rs_blob) {
        std::fprintf(stderr, "[FAIL] PKT-19: D3D12SerializeVersionedRootSignature failed\n");
        return false;
    }
    ID3D12RootSignature* game_rs = nullptr;
    const HRESULT hr_rs = Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
        dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&game_rs));
    rs_blob->Release();
    if (FAILED(hr_rs) || !game_rs) {
        std::fprintf(stderr, "[FAIL] PKT-19: Dev_CreateRootSignature failed\n");
        return false;
    }

    // 5. ScarlettXdatFssm VS + PS bauen (wie 07c8d51041e5_ps.dxbc: s8=Table0, s9:s10=RootConsts(b500), s11=SampHeap(kind=6))
    const std::vector<std::uint32_t> vs_isa = {
        EncVop2(27u, 1u, 0u, 129u),        // v_and_b32 v1, 1, v0 (gfx10 VOP2 op=27)
        EncVop1(6u, 2u, 256u + 1u),        // v_cvt_f32_u32 v2, v1
        EncVop2(8u, 2u, 2u, 246u),         // v_mul_f32 v2, 4.0f, v2
        EncVop2(3u, 4u, 2u, 243u),         // v_add_f32 v4, -1.0f, v2
        EncVop2(27u, 3u, 0u, 130u),        // v_and_b32 v3, 2, v0
        EncVop1(6u, 8u, 256u + 3u),        // v_cvt_f32_u32 v8, v3
        EncVop2(8u, 8u, 8u, 244u),         // v_mul_f32 v8, 2.0f, v8
        EncVop2(4u, 5u, 8u, 242u),         // v_sub_f32 v5, 1.0f, v8
        EncVop1(1u, 6u, 128u),             // v_mov_b32 v6, 0
        EncVop1(1u, 7u, 242u),             // v_mov_b32 v7, 1.0f
        EncExp0(12u, 0xFu, false, true),
        EncExp1(4u, 5u, 6u, 7u),
        EncSopp(1u, 0)
    };

    // PS:
    // - s8 = Table0 (tableBase = 68000)
    // - s9 = rc0 (Sampler-Index = 3 -> s0 = s9 << 4 = 48 -> s_load_dwordx4 s[12:15], s[40:41], s0 aus s11=SampHeap!)
    // - s10 = rc1 (Dynamischer Textur-Slot-Offset = 5 -> s1 = s10 << 5 = 160 -> s_load_dwordx8 s[24:31], s[8:9], s1!)
    // - Statischer Load: s_load_dwordx8 s[16:23], s[8:9], 0x0 (TexA t0, space1)
    // - Statischer StructuredBuffer-Load: s_load_dwordx4 s[32:35], s[8:9], 0x40 (doff=16 -> Slot +2 = t2, space1, Stride=16)
    // - UV = (0.5, 0.5) -> image_sample_lz TexA mit Sampler s[12:15] (Slot 3 LINEAR => R ~ 0.5!)
    // - image_sample_lz dynamische Tex s[24:31] mit Sampler s[12:15] (Slot 68005 => G = 200/255, nach Update B = 220/255!)
    // - buffer_load_dword v21, v20(=2), s[32:35], 0 idxen (Element 2 * Stride 16 = Byte 32 => A = 0.75!)
    const std::vector<std::uint32_t> ps_isa = {
        EncSop1(3u, 2u, 9u),               // s_mov_b32 s2, s9 (gfx10 SOP1 op=3: s_mov_b32)
        EncSop1(3u, 9u, 128u),             // s_mov_b32 s9, 0
        EncSop1(3u, 40u, 11u),             // s_mov_b32 s40, s11 (META kind=6 Sampler-Heap-Basis!)
        EncSop1(3u, 41u, 128u),            // s_mov_b32 s41, 0
        EncSop2(30u, 0u, 2u, 128u + 4u),   // s_lshl_b32 s0, s2, 4 (gfx10 SOP2 op=30: s_lshl_b32 -> 3*16=48)
        EncSop2(30u, 1u, 10u, 128u + 5u),  // s_lshl_b32 s1, s10, 5 (rc1 * 32 = 5*32=160)
        EncSmem0(3u, 16u, 8u), EncSmem1(124u, 0x00u),  // s_load_dwordx8 s[16:23], s[8:9], 0x0 (statisch TexA)
        EncSmem0(2u, 32u, 8u), EncSmem1(124u, 0x40u),  // s_load_dwordx4 s[32:35], s[8:9], 0x40 (doff=16 -> Slot +2 StructuredBuffer)
        EncSmem0(3u, 24u, 8u), EncSmem1(1u, 0u),       // s_load_dwordx8 s[24:31], s[8:9], s1 (DYNAMISCH Slot 68000 + 5 = 68005!)
        EncSmem0(2u, 12u, 40u), EncSmem1(0u, 0u),      // s_load_dwordx4 s[12:15], s[40:41], s0 (DYNAMISCH Sampler Slot 3!)
        EncVop1(1u, 4u, 240u),             // v_mov_b32 v4, 0.5f (U)
        EncVop1(1u, 5u, 240u),             // v_mov_b32 v5, 0.5f (V)
        EncMimg0(39u, 0xFu, 1u), EncMimg1(4u, 8u, 16u / 4u, 12u / 4u),   // image_sample_lz (gfx10 op=39) v[8:11], v[4:5], s[16:23], s[12:15]
        EncMimg0(39u, 0xFu, 1u), EncMimg1(4u, 16u, 24u / 4u, 12u / 4u),  // image_sample_lz v[16:19], v[4:5], s[24:31], s[12:15]
        EncVop1(1u, 20u, 130u),            // v_mov_b32 v20, 2 (Element-Index 2!)
        EncMubuf0(12u, false, true, 0u), EncMubuf1(20u, 21u, 32u / 4u, 128u), // buffer_load_dword v21, v20, s[32:35], 0 idxen
        // Kombiniere R = v8 (TexA Linear ~0.5), G = v17 (DynTex.g), B = v18 (DynTex.b), A = v21 (StructuredBuf[2] = 0.75)
        EncExp0(0u, 0xFu, false, true),
        EncExp1(8u, 17u, 18u, 21u),
        EncSopp(1u, 0)
    };

    const SignatureElement vs_in{"SV_VertexID", 0, 6, 1, 0, 1, 1, 0};
    const SignatureElement pos_el{"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 0};
    const SignatureElement rt_el{"SV_Target", 0, 64, 3, 0, 0xF, 0xF, 0};

    const auto vs_dxbc = BuildFssmDxbc(ShaderStage::Vertex, 4, 0x20u, {vs_in}, {pos_el}, {}, {}, {}, vs_isa);
    const std::vector<PsvBindSpec> ps_psv = {
        {2u, 0u, 500u, 13u}, // CBV b500, space0 (RootConstants -> 2 Dwords!)
        {3u, 1u, 0u, 2u},    // Texture2D t0, space1
        {5u, 1u, 2u, 12u},   // StructuredBuffer t2, space1
    };
    const std::vector<RawRsrc> ps_rsrc = {
        {0x300u, 0u, 0u, 4u, 0u, 8u, 8u},   // t0, space1 @ s8 + 0 dwords
        {0x300u, 16u, 2u, 16u, 0u, 8u, 4u}, // t2, space1 @ s8 + 16 dwords (StructuredBuffer Stride=16!)
        {0x002u, 0u, 500u, 0u, 1u, 9u, 4u}, // b500, space0
    };
    const std::vector<RawMeta> ps_meta = {
        {3u, 0u, 1u, 0u, 0x0008u},   // Table 0 @ s8
        {3u, 16u, 1u, 2u, 0x0008u},  // Table 0 @ s8 + 16
        {0u, 0u, 2u, 500u, 0x0109u}, // RootConstants: 2 Dwords @ b500, root=1, s9..s10
        {6u, 0u, 1u, 0u, 0x000Bu},   // META kind=6: SAMPLER_HEAP_DIRECTLY_INDEXED Basis in s11!
    };
    const auto ps_dxbc = BuildFssmDxbc(ShaderStage::Pixel, 5, 0u, {pos_el}, {rt_el}, ps_psv, ps_rsrc, ps_meta, ps_isa);

    D3D12_GRAPHICS_PIPELINE_STATE_DESC gpso_desc{};
    gpso_desc.pRootSignature = game_rs;
    gpso_desc.VS = {vs_dxbc.data(), vs_dxbc.size()};
    gpso_desc.PS = {ps_dxbc.data(), ps_dxbc.size()};
    gpso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    gpso_desc.SampleMask = 0xFFFFFFFFu;
    gpso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gpso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gpso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gpso_desc.NumRenderTargets = 1u;
    gpso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gpso_desc.SampleDesc.Count = 1u;

    xsx::d3d::XsxD3D12Telemetry tel_pre{};
    diag->GetTelemetry(&tel_pre);
    void* gpso = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x50)(
            dev, &gpso_desc, xsx::d3d::kIidID3D12PipelineState, &gpso)) || !gpso) {
        std::fprintf(stderr, "[FAIL] PKT-19: Dev_CreateGraphicsPipelineState with game RootSignature failed\n");
        return false;
    }
    xsx::d3d::XsxD3D12Telemetry tel_post_gpso{};
    diag->GetTelemetry(&tel_post_gpso);
    if (tel_post_gpso.native_pso_count <= tel_pre.native_pso_count) {
        std::fprintf(stderr, "[FAIL] PKT-19: Graphics PSO with game RootSignature did not create a native D3D12 PSO\n");
        return false;
    }

    // 6. RenderTarget 8x8 + RTV + Readback-Buffer
    D3D12_HEAP_PROPERTIES def_hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rt_rd{};
    rt_rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_rd.Width = 8u;
    rt_rd.Height = 8u;
    rt_rd.DepthOrArraySize = 1u;
    rt_rd.MipLevels = 1u;
    rt_rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_rd.SampleDesc.Count = 1u;
    rt_rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    void* rt_tex = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                          const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                          const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &def_hp, D3D12_HEAP_FLAG_NONE, &rt_rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
        nullptr, xsx::d3d::kIidID3D12Resource, &rt_tex);

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    void* rtv_heap = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
    const std::uint64_t rtv_cpu = Vtbl<std::uint64_t(WINAPI*)(void*)>(rtv_heap, 0x48)(rtv_heap);
    Vtbl<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(
        dev, rt_tex, nullptr, rtv_cpu);

    D3D12_HEAP_PROPERTIES rb_hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rb_rd{};
    rb_rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rb_rd.Width = 256u * 8u;
    rb_rd.Height = 1u;
    rb_rd.DepthOrArraySize = 1u;
    rb_rd.MipLevels = 1u;
    rb_rd.SampleDesc.Count = 1u;
    rb_rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    void* rb_buf = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                          const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                          const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &rb_hp, D3D12_HEAP_FLAG_NONE, &rb_rd, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, xsx::d3d::kIidID3D12Resource, &rb_buf);

    auto run_draw_and_read = [&](std::uint32_t samp_slot, std::uint32_t dyn_tex_off, std::uint32_t& out_rgba) -> bool {
        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, gpso, 0u);
        void* heaps[2] = {cbv_heap, samp_heap};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 2u, heaps);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x110)(cl, game_rs);

        // Uebergebe PLACED-CPU-VA fuer Slot 68000 (wie RAGE auf Xbox!)
        const std::uint64_t placed_tbl_va = reinterpret_cast<std::uint64_t>(cbv_mem) +
                                            static_cast<std::uint64_t>(kTableBaseSlot) * cbv_incr;
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t)>(cl, 0x120)(cl, 0u, placed_tbl_va);
        const std::uint32_t rcs[2] = {samp_slot, dyn_tex_off};
        Vtbl<void(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(cl, 0x140)(cl, 1u, 2u, rcs, 0u);

        const float clear_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{static_cast<SIZE_T>(rtv_cpu)};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(
            cl, 0x190)(cl, 1u, &rtv_h, FALSE, nullptr);
        Vtbl<void(WINAPI*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*)>(
            cl, 0x1A0)(cl, rtv_h, clear_col, 0u, nullptr);

        D3D12_VIEWPORT vp{0.0f, 0.0f, 8.0f, 8.0f, 0.0f, 1.0f};
        D3D12_RECT sc{0, 0, 8, 8};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*)>(cl, 0xA8)(cl, 1u, &vp);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RECT*)>(cl, 0xB0)(cl, 1u, &sc);
        Vtbl<void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY)>(cl, 0xA0)(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl, 0x60)(cl, 3u, 1u, 0u, 0u);

        D3D12_TEXTURE_COPY_LOCATION dst_loc{};
        dst_loc.pResource = static_cast<ID3D12Resource*>(rb_buf);
        dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 8u, 8u, 1u, 256u};
        D3D12_TEXTURE_COPY_LOCATION src_loc{};
        src_loc.pResource = static_cast<ID3D12Resource*>(rt_tex);
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_loc.SubresourceIndex = 0u;
        Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                           const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
            cl, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);

        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        void* lists[1] = {cl};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, lists);
        if (!WaitQueueIdle(q, dev)) return false;

        std::uint32_t* px = nullptr;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                rb_buf, 0u, nullptr, reinterpret_cast<void**>(&px))) || !px) {
            return false;
        }
        out_rgba = px[0];
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
        return true;
    };

    // Draw #1: Sampler Slot 3 (LINEAR -> R ~ 127..128), DynTex +5 (TexB -> G=200, B=0), StructuredBuf[2] (A=191)
    std::uint32_t px1 = 0u;
    if (!run_draw_and_read(3u, 5u, px1)) {
        std::fprintf(stderr, "[FAIL] PKT-19: Draw #1 failed\n");
        return false;
    }
    const int r1 = static_cast<int>(px1 & 0xFFu);
    const int g1 = static_cast<int>((px1 >> 8) & 0xFFu);
    const int b1 = static_cast<int>((px1 >> 16) & 0xFFu);
    const int a1 = static_cast<int>((px1 >> 24) & 0xFFu);
    if (std::abs(r1 - 128) > 2 || std::abs(g1 - 200) > 1 || b1 != 0 || std::abs(a1 - 191) > 1) {
        std::fprintf(stderr,
                     "[FAIL] PKT-19: Draw #1 pixel mismatch got RGBA=(%d,%d,%d,%d) expected (~128,200,0,191)\n",
                     r1, g1, b1, a1);
        return false;
    }

    // Gegenprobe Sampler Slot 0 (POINT -> R muss 0 oder 255 sein, NICHT 128!) + Idle-WriteWatch-Pruefung (0 Dirty-Pages!)
    diag->ResetPlacedHeapWatchTelemetry();
    std::uint32_t px_pt = 0u;
    if (!run_draw_and_read(0u, 5u, px_pt)) {
        std::fprintf(stderr, "[FAIL] PKT-19: Draw #1b (Point Sampler) failed\n");
        return false;
    }
    const int r_pt = static_cast<int>(px_pt & 0xFFu);
    xsx::d3d::XsxPlacedHeapWatchTelemetry ww_idle{};
    diag->GetPlacedHeapWatchTelemetry(&ww_idle);
    if ((r_pt != 0 && r_pt != 255) || ww_idle.dirty_pages_observed != 0u ||
        ww_idle.idle_fast_exits < 2u || ww_idle.fallback_scans != 0u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-19: Point-sampler/Idle-WriteWatch check failed r_pt=%d dirty=%llu idle=%llu fb=%llu\n",
                     r_pt, static_cast<unsigned long long>(ww_idle.dirty_pages_observed),
                     static_cast<unsigned long long>(ww_idle.idle_fast_exits),
                     static_cast<unsigned long long>(ww_idle.fallback_scans));
        return false;
    }

    // Einzel-T#-Update auf Slot 68005 (TexB Gruen -> TexC Blau 220) -> genau 1 Dirty-4KiB-Seite!
    diag->ResetPlacedHeapWatchTelemetry();
    std::memcpy(cbv_mem + (kTableBaseSlot + 5u) * cbv_incr, t_c, sizeof(t_c));
    std::uint32_t px2 = 0u;
    if (!run_draw_and_read(3u, 5u, px2)) {
        std::fprintf(stderr, "[FAIL] PKT-19: Draw #2 after single-slot T# update failed\n");
        return false;
    }
    xsx::d3d::XsxPlacedHeapWatchTelemetry ww_upd{};
    diag->GetPlacedHeapWatchTelemetry(&ww_upd);
    const int r2 = static_cast<int>(px2 & 0xFFu);
    const int g2 = static_cast<int>((px2 >> 8) & 0xFFu);
    const int b2 = static_cast<int>((px2 >> 16) & 0xFFu);
    const int a2 = static_cast<int>((px2 >> 24) & 0xFFu);
    if (ww_upd.dirty_pages_observed != 1u || ww_upd.descriptors_materialized != 1u ||
        ww_upd.fallback_scans != 0u || std::abs(r2 - 128) > 2 || g2 != 0 ||
        std::abs(b2 - 220) > 1 || std::abs(a2 - 191) > 1) {
        std::fprintf(stderr,
                     "[FAIL] PKT-19: Single-T# WriteWatch update failed dirty=%llu mat=%llu RGBA=(%d,%d,%d,%d)\n",
                     static_cast<unsigned long long>(ww_upd.dirty_pages_observed),
                     static_cast<unsigned long long>(ww_upd.descriptors_materialized),
                     r2, g2, b2, a2);
        return false;
    }

    // 7. Compute-Shader-Gegenprobe: USER_SGPR_COUNT=7 (gid.x in s7!) + META kind=5 (s6 = ResourceDescriptorHeap-Basis!)
    //    Dispatch(3, 1, 1) liest Dword 0 (=42) aus Slot 68002 via s_load_dwordx4 s[0:3], s[6:7], s0 (>>5u!)
    //    und schreibt gid.x * 100 + 42 nach RWByteAddressBuffer u0 (RootUAV Param 0).
    D3D12_ROOT_PARAMETER1 cs_rp[2]{};
    cs_rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    cs_rp[0].Descriptor.ShaderRegister = 0u;
    cs_rp[0].Descriptor.RegisterSpace = 0u;
    cs_rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    cs_rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cs_rp[1].Constants.ShaderRegister = 500u;
    cs_rp[1].Constants.RegisterSpace = 0u;
    cs_rp[1].Constants.Num32BitValues = 1u;
    cs_rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC cs_vrs{};
    cs_vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    cs_vrs.Desc_1_1.NumParameters = 2u;
    cs_vrs.Desc_1_1.pParameters = cs_rp;
    ID3DBlob* cs_rsb = nullptr;
    D3D12SerializeVersionedRootSignature(&cs_vrs, &cs_rsb, nullptr);
    ID3D12RootSignature* cs_rs = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
        dev, 0u, cs_rsb->GetBufferPointer(), cs_rsb->GetBufferSize(), __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&cs_rs));
    cs_rsb->Release();

    // CS: s4:s5 = RootUAV u0, s6 = rc0 (Byte-Offset = 68002 * 32), s7 = META kind=5 (ResHeap-Basis), USER_SGPR_COUNT = 8 -> s8 = gid.x!
    const std::vector<std::uint32_t> cs_isa = {
        EncSop1(3u, 20u, 8u),              // s_mov_b32 s20, s8 (gid.x!)
        EncSop1(3u, 10u, 7u),              // s_mov_b32 s10, s7 (META kind=5 Basis = 0)
        EncSop1(3u, 11u, 128u),            // s_mov_b32 s11, 0
        EncSmem0(2u, 0u, 10u), EncSmem1(6u, 0u),      // s_load_dwordx4 s[0:3], s[10:11], s6 (>>5u => 68002!)
        EncSmem0(8u, 12u, 0u), EncSmem1(124u, 0u),    // s_buffer_load_dword s12, s[0:3], 0 (-> 42!)
        EncSop2(38u, 13u, 20u, 128u + 64u),           // s_mul_i32 s13, s20, 64 (gfx10 SOP2 op=38: s_mul_i32 -> gid.x*64)
        EncSop2(2u, 13u, 13u, 12u),                   // s_add_i32 s13, s13, s12 (gid.x * 64 + 42)
        EncSop2(30u, 14u, 20u, 128u + 2u),            // s_lshl_b32 s14, s20, 2 (gid.x * 4)
        EncVop1(1u, 1u, 14u),                         // v_mov_b32 v1, s14
        EncVop1(1u, 2u, 13u),                         // v_mov_b32 v2, s13
        EncMubuf0(28u, true, false, 0u), EncMubuf1(1u, 2u, 4u / 4u, 128u), // buffer_store_dword v2, v1, s[4:7], 0 offen
        EncSopp(1u, 0)
    };
    const std::vector<PsvBindSpec> cs_psv = {
        {2u, 0u, 500u, 13u},
        {7u, 0u, 0u, 11u}, // UavRaw u0, space0
    };
    const std::vector<RawMeta> cs_meta = {
        {2u, 0u, 2u, 0u, 0x0004u},   // RootUAV u0 @ root=0, s4..s5
        {0u, 0u, 1u, 500u, 0x0106u}, // RootConst 1 Dword @ b500, root=1, s6
        {5u, 0u, 1u, 0u, 0x0007u},   // META kind=5 @ s7!
    };
    // stage_flags: (8 << 16) | 0x20 -> USER_SGPR_COUNT = 8 (s8 = gid.x!), Wave32
    const auto cs_dxbc = BuildFssmDxbc(ShaderStage::Compute, 11, (8u << 16) | 0x20u, {}, {}, cs_psv, {}, cs_meta, cs_isa, 1u);

    D3D12_COMPUTE_PIPELINE_STATE_DESC cpso_desc{};
    cpso_desc.pRootSignature = cs_rs;
    cpso_desc.CS = {cs_dxbc.data(), cs_dxbc.size()};
    void* cpso = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x58)(
            dev, &cpso_desc, xsx::d3d::kIidID3D12PipelineState, &cpso)) || !cpso) {
        std::fprintf(stderr, "[FAIL] PKT-19: Dev_CreateComputePipelineState failed\n");
        return false;
    }
    xsx::d3d::XsxD3D12Telemetry tel_post_cpso{};
    diag->GetTelemetry(&tel_post_cpso);
    if (tel_post_cpso.native_pso_count <= tel_post_gpso.native_pso_count) {
        std::fprintf(stderr, "[FAIL] PKT-19: Compute PSO with game RootSignature did not create a native D3D12 PSO\n");
        return false;
    }

    D3D12_RESOURCE_DESC uav_rd = sb_rd;
    uav_rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    void* out_uav = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                          const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                          const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &def_hp, D3D12_HEAP_FLAG_NONE, &uav_rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
        nullptr, xsx::d3d::kIidID3D12Resource, &out_uav);
    const std::uint64_t uav_va = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(out_uav, 0x58)(out_uav);

    Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, cpso, 0u);
    void* cs_heaps[1] = {cbv_heap};
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 1u, cs_heaps);
    Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, cs_rs);
    Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x168)(cl, 0u, uav_va); // SetComputeRootUAV
    const std::uint32_t cs_off_bytes = (kTableBaseSlot + 2u) * 32u; // Slot 68002 * 32B!
    Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(cl, 0x128)(cl, 1u, cs_off_bytes, 0u);
    Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(cl, 0x70)(cl, 3u, 1u, 1u); // Dispatch(3, 1, 1)
    Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(cl, rb_buf, 0ULL, out_uav, 0ULL, 16ULL);
    Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
    void* cs_lists[1] = {cl};
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cs_lists);
    WaitQueueIdle(q, dev);

    std::uint32_t* cs_out = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
        rb_buf, 0u, nullptr, reinterpret_cast<void**>(&cs_out));
    const bool cs_ok = cs_out && cs_out[0] == 42u && cs_out[1] == 106u && cs_out[2] == 170u;
    if (cs_out) {
        if (!cs_ok) {
            ShaderRecompiler dbg_rec;
            const auto dbg_rr = dbg_rec.Recompile(cs_dxbc.data(), cs_dxbc.size(), ShaderStage::Compute);
            std::fprintf(stderr,
                         "[FAIL] PKT-19: CS USER_SGPR/META5 mismatch got (%u, %u, %u) expected (42, 106, 170)\n--- CS HLSL ---\n%s\n---------------\n",
                         cs_out[0], cs_out[1], cs_out[2], dbg_rr.hlsl_source.c_str());
        }
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
    }

    // Cleanup
    Vtbl<ULONG(WINAPI*)(void*)>(out_uav, 0x10)(out_uav);
    Vtbl<ULONG(WINAPI*)(void*)>(cpso, 0x10)(cpso);
    cs_rs->Release();
    Vtbl<ULONG(WINAPI*)(void*)>(rb_buf, 0x10)(rb_buf);
    Vtbl<ULONG(WINAPI*)(void*)>(rtv_heap, 0x10)(rtv_heap);
    Vtbl<ULONG(WINAPI*)(void*)>(rt_tex, 0x10)(rt_tex);
    Vtbl<ULONG(WINAPI*)(void*)>(gpso, 0x10)(gpso);
    game_rs->Release();
    Vtbl<ULONG(WINAPI*)(void*)>(sbuf, 0x10)(sbuf);
    Vtbl<ULONG(WINAPI*)(void*)>(tex_c, 0x10)(tex_c);
    Vtbl<ULONG(WINAPI*)(void*)>(tex_b, 0x10)(tex_b);
    Vtbl<ULONG(WINAPI*)(void*)>(tex_a, 0x10)(tex_a);
    Vtbl<ULONG(WINAPI*)(void*)>(samp_heap, 0x10)(samp_heap);
    Vtbl<ULONG(WINAPI*)(void*)>(cbv_heap, 0x10)(cbv_heap);
    XMemFree(samp_mem, 0ULL);
    XMemFree(cbv_mem, 0ULL);
    Vtbl<ULONG(WINAPI*)(void*)>(cl, 0x10)(cl);
    Vtbl<ULONG(WINAPI*)(void*)>(alloc, 0x10)(alloc);
    Vtbl<ULONG(WINAPI*)(void*)>(q, 0x10)(q);
    Vtbl<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);

    if (!cs_ok) return false;

    std::printf("[PASS] PKT-19 GPU Descriptor-Index & WriteWatch Oracle verified (tableBase=%u > 65535, "
                "samp3_R=%d vs samp0_R=%d, dyn_G=%d->B=%d, struct_A=%d, CS=(42,106,170), idle_dirty=0, upd_dirty=1)\n",
                kTableBaseSlot, r1, r_pt, g1, b2, a1);
    return true;
}

} // namespace xsx::shader
