#include "d3d12_xs_binding_oracle_tests.h"

#include "shader/dxc_compiler.h"
#include "shader/dxbc_container.h"
#include "shader/hlsl_emitter.h"
#include "shader/scarlett_root_abi.h"
#include "shader/shader_recompiler.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <functional>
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

// PKT-33 (RA N-02): guest descriptor indices pass through Rdna2_HeapSlot(sN, pc). Tests of the view class read the
// source with the bare register again.
std::string StripHeapSlot(std::string s) {
    for (std::size_t p = s.find("Rdna2_HeapSlot(s"); p != std::string::npos; p = s.find("Rdna2_HeapSlot(s", p)) {
        const std::size_t a = p + 15u;
        const std::size_t c = s.find(", ", a);
        const std::size_t e = c == std::string::npos ? c : s.find("u)", c);
        if (c == std::string::npos || e == std::string::npos || c - a > 4u) { ++p; continue; }
        s = s.substr(0, p) + s.substr(a, c - a) + s.substr(e + 2u);
    }
    return s;
}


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
    bool complete = ev && SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, void*, UINT64)>(q, 0x80)(q, fence, 1ULL));
    const auto value = Vtbl<UINT64(WINAPI*)(void*)>(fence, 0x40)(fence);
    complete = complete && value != UINT64_MAX;
    if (complete && value < 1ULL) {
        complete = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT64, HANDLE)>(fence, 0x48)(fence, 1ULL, ev)) &&
                   WaitForSingleObject(ev, 5000u) == WAIT_OBJECT_0;
    }
    if (ev) CloseHandle(ev);
    Vtbl<ULONG(WINAPI*)(void*)>(fence, 0x10)(fence);
    return complete;
}

struct PlacedBufferFixture {
    void* device;
    void* queue;
    void* list;
    void* allocator;
    void* heap;
    ID3D12RootSignature* root;
    void* upload;
    void* output;
    void* readback;
    UINT64 table;
    UINT increment;
};

// Command memory (command-list slot 148, +0x4A0) bound as a root SRV before the title writes it, as
// XboxBvhBuilder does. The dispatch must see the bytes present at submission, also beyond 4 KiB.
bool TestCommandMemoryRootSrv(const PlacedBufferFixture& f) {
    D3D12_ROOT_PARAMETER1 rp[2]{};
    rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 2u;
    vrs.Desc_1_1.pParameters = rp;
    ID3DBlob* rs_blob = nullptr;
    if (FAILED(D3D12SerializeVersionedRootSignature(&vrs, &rs_blob, nullptr)) || !rs_blob) return false;
    ID3D12RootSignature* rs = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(f.device, 0x80)(
        f.device, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
        reinterpret_cast<void**>(&rs));
    rs_blob->Release();
    if (!rs) return false;
    // s[4:5] = root UAV u0, s[8:9] = root SRV t0.
    const std::vector<std::uint32_t> isa{
        EncSmem0(0u, 12u, 8u), EncSmem1(125u, 0u),       // s_load_dword s12, s[8:9], 0
        EncSmem0(0u, 13u, 8u), EncSmem1(125u, 0x2000u),  // s_load_dword s13, s[8:9], 0x2000
        EncVop1(1u, 1u, 128u),                           // v_mov_b32 v1, 0
        EncVop1(1u, 2u, 12u),                            // v_mov_b32 v2, s12
        EncVop1(1u, 3u, 13u),                            // v_mov_b32 v3, s13
        EncMubuf0(28u, true, false, 0u), EncMubuf1(1u, 2u, 1u, 128u),  // buffer_store_dword v2, v1, s[4:7], 0 offen
        EncMubuf0(28u, true, false, 4u), EncMubuf1(1u, 3u, 1u, 128u),  // buffer_store_dword v3, v1, s[4:7], 0 offen offset:4
        EncSopp(1u, 0)
    };
    const auto cs = BuildFssmDxbc(ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
                                  {{4u, 0u, 0u, 11u}, {7u, 0u, 0u, 11u}}, {},
                                  {{2u, 0u, 2u, 0u, 0x0004u}, {1u, 0u, 2u, 0u, 0x0108u}}, isa, 1u);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = rs;
    pd.CS = {cs.data(), cs.size()};
    void* pso = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(f.device, 0x58)(
            f.device, &pd, xsx::d3d::kIidID3D12PipelineState, &pso)) || !pso) {
        rs->Release();
        return false;
    }
    using AllocFn = void*(WINAPI*)(void*, std::uint64_t, std::uint64_t);
    const auto allocate = Vtbl<AllocFn>(f.list, 0x4A0);
    const auto reset = [&] {
        return SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(f.list, 0x458)(f.list, f.allocator, pso, 0));
    };
    bool ok = reset();
    auto* memory = static_cast<std::uint32_t*>(allocate(f.list, 0x3000u, 16u));
    auto* second = static_cast<std::uint8_t*>(allocate(f.list, 40u, 8u));
    const auto base = reinterpret_cast<std::uintptr_t>(memory);
    ok = ok && memory && second && (base & 15u) == 0u && (reinterpret_cast<std::uintptr_t>(second) & 7u) == 0u &&
         base + 0x3000u <= reinterpret_cast<std::uintptr_t>(second) && base + 0x3000u <= (1ULL << 40);
    ok = ok && allocate(f.list, 16u, 3u) == nullptr;  // alignment must be a power of two
    if (ok) {
        const UINT64 uav_va = Vtbl<UINT64(WINAPI*)(void*)>(f.output, 0x58)(f.output);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(f.list, 0x108)(f.list, rs);
        Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(f.list, 0x168)(f.list, 0u, uav_va);
        Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(f.list, 0x158)(f.list, 1u, base);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x70)(f.list, 1u, 1u, 1u);
        Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(f.list, 0x78)(f.list, f.readback, 0u, f.output, 0u, 8u);
        // The title fills command memory after recording the dispatch and before submitting it.
        memory[0] = 0x600DF00Du;
        memory[0x2000u / 4u] = 0xC0FFEE42u;
        ok = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*)>(f.list, 0x48)(f.list));
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.queue, 0x50)(f.queue, 1u, &f.list);
        ok = ok && WaitQueueIdle(f.queue, f.device);
        std::uint32_t* words = nullptr;
        const D3D12_RANGE read{0, 8};
        if (ok && SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(f.readback, 0x40)(
                      f.readback, 0u, &read, reinterpret_cast<void**>(&words))) && words) {
            const bool values = words[0] == 0x600DF00Du && words[1] == 0xC0FFEE42u;
            if (!values) std::fprintf(stderr, "[FAIL] Command memory root SRV read %08x %08x\n", words[0], words[1]);
            ok = values;
            const D3D12_RANGE none{};
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(f.readback, 0x48)(f.readback, 0u, &none);
        } else {
            ok = false;
        }
        // After a reset the list reuses its command memory.
        ok = ok && reset() && allocate(f.list, 0x3000u, 16u) == memory &&
             SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*)>(f.list, 0x48)(f.list));
    }
    Vtbl<ULONG(WINAPI*)(void*)>(pso, 0x10)(pso);
    rs->Release();
    if (ok) std::puts("[PASS] Command memory bound as root SRV reads the bytes present at submission");
    else std::fprintf(stderr, "[FAIL] Command memory (+0x4A0) as root SRV\n");
    return ok;
}

bool TestRawUavLoadClass() {
    // Load the same portable table in a CS and PS. S16 merges two different
    // descriptor classes. S20 indexes the same table dynamically.
    const std::vector<std::uint32_t> isa{
        EncSmem0(2, 0, 8), EncSmem1(125, 0),
        EncSmem0(2, 4, 8), EncSmem1(125, 32),
        EncMubuf0(12, false, false, 8), EncMubuf1(0, 1, 0),
        EncMubuf0(12, false, false, 8), EncMubuf1(0, 2, 1),
        EncSmem0(8, 24, 4), EncSmem1(125, 8),
        EncSopp(4, 2), EncSop1(3, 16, 4), EncSopp(2, 1), EncSop1(3, 16, 0),
        EncMubuf0(12, false, false, 8), EncMubuf1(0, 3, 4),
        EncSmem0(2, 20, 8), EncSmem1(18, 0),
        EncMubuf0(12, false, false, 8), EncMubuf1(0, 4, 5),
        EncSopp(1, 0)
    };
    for (const auto stage : {ShaderStage::Compute, ShaderStage::Pixel}) {
        const auto blob = BuildFssmDxbc(stage, stage == ShaderStage::Compute ? 11 : 5, (10u << 16) | 0x20u,
            {}, {}, {{4, 1, 0, 11}, {7, 1, 1, 11}},
            {{0x300, 0, 0, 4, 0, 8, 4}, {0x303, 8, 1, 4, 0, 8, 4}},
            {{3, 0, 1, 0, 0x0008}, {3, 8, 1, 1, 0x0008}}, isa, 1);
        ParsedShaderContainer container{};
        if (!ParseShaderContainer(blob.data(), blob.size(), stage, container)) return false;
        const auto code = DecodeRdna2Program(container.rdna2_words, container.is_wave32);
        const auto result = EmitHlslFromSsa(container, BuildSsaProgram(stage, code), 6);
        const auto source = StripHeapSlot(result.source);
        const auto has = [&](const char* declaration) { return source.find(declaration) != std::string::npos; };
        // PKT-33 (RA P0-04): the s_buffer_load of the raw UAV V# keeps the RW view in its heap-index branch.
        if (result.dropped_instructions ||
            !has("{ RWByteAddressBuffer _bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(s4)]") ||
            !has("uint _sl = s4;") || !has("RWByteAddressBuffer _sbuf = ResourceDescriptorHeap[NonUniformResourceIndex(_hs)]") ||
            !has("{ ByteAddressBuffer _bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(s0)]") ||
            !has("{ ByteAddressBuffer _bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(s16)]") ||
            !has("{ ByteAddressBuffer _bsrv = ResourceDescriptorHeap[NonUniformResourceIndex(s20)]")) {
            std::fprintf(stderr, "[FAIL] RAW UAV handle class and unresolved descriptor paths (stage %u)\n", UINT(stage));
            return false;
        }
    }
    return true;
}

bool TestImageUavLoadClass() {
    // Load a portable table containing SRV Texture2D at slot 0 (s[0:7]) and UAV RWTexture2D at slot 1 (s[16:23]).
    // Verify image_get_resinfo + image_load + image_store on s16 use RWTexture2D (2D Load / 2-arg GetDimensions),
    // while SRV s0 and merged SRV/UAV branch s24 use Texture2D (3D Load with mip).
    const std::vector<std::uint32_t> isa{
        EncVop1(1u, 0u, 128u),
        EncVop1(1u, 1u, 128u),
        EncSmem0(3u, 0u, 8u), EncSmem1(125u, 0u),     // s_load_dwordx8 s[0:7], s[8:9], 0 (SRV Texture2D)
        EncSmem0(3u, 16u, 8u), EncSmem1(124u, 32u),   // s_load_dwordx8 s[16:23], s[8:9], 32 (UAV RWTexture2D, soffset=0x7c)
        EncMimg0(14u, 0xFu, 1u), EncMimg1(0u, 2u, 4u, 0u), // image_get_resinfo v[2:5], v0, s[16:23]
        EncMimg0(0u, 0xFu, 1u), EncMimg1(0u, 6u, 4u, 0u),  // image_load v[6:9], v[0:1], s[16:23]
        EncMimg0(0u, 0xFu, 1u), EncMimg1(0u, 10u, 0u, 0u), // image_load v[10:13], v[0:1], s[0:7]
        EncMimg0(8u, 0xFu, 1u), EncMimg1(0u, 6u, 4u, 0u),  // image_store v[6:9], v[0:1], s[16:23]
        EncSopp(4u, 2), EncSop1(3u, 24u, 16u), EncSopp(2u, 1), EncSop1(3u, 24u, 0u),
        EncMimg0(0u, 0xFu, 1u), EncMimg1(0u, 14u, 6u, 0u), // image_load v[14:17], v[0:1], s[24:31] (merged SRV/UAV -> Texture2D)
        EncSopp(1u, 0)
    };
    for (const auto stage : {ShaderStage::Compute, ShaderStage::Pixel}) {
        const auto blob = BuildFssmDxbc(stage, stage == ShaderStage::Compute ? 11 : 5, (12u << 16) | 0x20u,
            {}, {}, {{3u, 1u, 0u, 2u}, {6u, 1u, 1u, 2u}},
            {{0x300u, 0u, 0u, 4u, 0u, 8u, 8u}, {0x303u, 8u, 1u, 4u, 0u, 8u, 8u}},
            {{3u, 0u, 1u, 0u, 0x0008u}, {3u, 8u, 1u, 1u, 0x0008u}}, isa, 1u);
        ParsedShaderContainer container{};
        if (!ParseShaderContainer(blob.data(), blob.size(), stage, container)) return false;
        const auto code = DecodeRdna2Program(container.rdna2_words, container.is_wave32);
        const auto result = EmitHlslFromSsa(container, BuildSsaProgram(stage, code), 6);
        const auto source = StripHeapSlot(result.source);
        const auto has = [&](const char* snippet) { return source.find(snippet) != std::string::npos; };
        if (result.dropped_instructions ||
            !has("{ RWTexture2D<float4> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s16)]; { uint _tw = 0u, _th = 1u, _td = 1u, _tl = 1u; _btex.GetDimensions(_tw, _th);") ||
            !has("{ RWTexture2D<float4> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s16)]; { float4 _img = float4(0.0f, 0.0f, 0.0f, 0.0f); _img = _btex.Load(int2(") ||
            !has("{ Texture2D<float4> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s0)]; { float4 _img = float4(0.0f, 0.0f, 0.0f, 0.0f); _img = _btex.Load(int3(") ||
            !has("{ Texture2D<float4> _btex = ResourceDescriptorHeap[NonUniformResourceIndex(s24)]; { float4 _img = float4(0.0f, 0.0f, 0.0f, 0.0f); _img = _btex.Load(int3(")) {
            std::fprintf(stderr, "[FAIL] Image UAV handle class / Load / GetDimensions mismatch (stage %u)\n%s\n",
                         UINT(stage), source.c_str());
            return false;
        }
        if (stage == ShaderStage::Compute) {
            ShaderRecompiler recompiler;
            const auto compiled = recompiler.Recompile(blob.data(), blob.size(), ShaderStage::Compute);
            if (!compiled.success || compiled.dxil_bytecode.empty()) {
                std::fprintf(stderr, "[FAIL] Image UAV Compute DXIL compile failed: %s\n", compiled.diagnostic.c_str());
                return false;
            }
        }
    }
    return true;
}

bool TestPlacedBufferAddresses(PlacedBufferFixture f) {
    const auto guest_heap = f.heap;
    const auto guest_table = f.table;
    constexpr UINT stride = 512, count = 384;
    constexpr UINT probe_offset = (count - 1) * stride + 28;
    const std::vector<std::uint32_t> isa{
        EncSmem0(2, 0, 8), EncSmem1(125, 0),      // null soffset, table slot 0, structured input
        EncSmem0(2, 4, 8), EncSmem1(125, 32),     // null soffset, table slot 1, raw output
        EncVop1(1, 0, 255), probe_offset,
        EncMubuf0(12, true, false), EncMubuf1(0, 1, 0),
        EncMubuf0(28, false, false), EncMubuf1(0, 1, 1),
        EncMubuf0(12, false, false, 16), EncMubuf1(0, 2, 1), // V# and scalar reads through the RAW UAV.
        EncSmem0(8, 12, 4), EncSmem1(125, 16),
        EncVop1(1, 3, 12),
        EncMubuf0(28, false, false, 20), EncMubuf1(0, 2, 1),
        EncMubuf0(28, false, false, 24), EncMubuf1(0, 3, 1),
        EncSopp(1, 0)
    };
    const auto shader = BuildFssmDxbc(ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
        {{5, 1, 0, 12}, {7, 1, 1, 11}}, {{0x300, 0, 0, stride, 0, 8, 4}, {0x303, 8, 1, 4, 0, 8, 4}},
        {{3, 0, 1, 0, 0x0008}, {3, 8, 1, 1, 0x0008}}, isa, 1);
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline_desc{};
    pipeline_desc.pRootSignature = f.root;
    pipeline_desc.CS = {shader.data(), shader.size()};
    Microsoft::WRL::ComPtr<IUnknown> pipeline;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(f.device, 0x58)(
            f.device, &pipeline_desc, xsx::d3d::kIidID3D12PipelineState,
            reinterpret_cast<void**>(pipeline.GetAddressOf()))) || !pipeline) return false;

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = UINT64(count + 2) * stride;
    buffer.Height = 1;
    buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    Microsoft::WRL::ComPtr<IUnknown> gpu_buffer;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
            D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(f.device, 0xD8)(
            f.device, &heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr,
            xsx::d3d::kIidID3D12Resource, reinterpret_cast<void**>(gpu_buffer.GetAddressOf()))) || !gpu_buffer) return false;
    const UINT64 gpu = Vtbl<UINT64(WINAPI*)(void*)>(gpu_buffer.Get(), 0x58)(gpu_buffer.Get());

    D3D12_UNORDERED_ACCESS_VIEW_DESC output{};
    output.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    output.Format = DXGI_FORMAT_R32_TYPELESS;
    output.Buffer.NumElements = 8;
    output.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(f.device, 0x98)(
        f.device, f.output, nullptr, &output, f.table + f.increment);
    struct { D3D12_SHADER_RESOURCE_VIEW_DESC view{}; UINT64 address = 0; } placed;
    placed.view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    placed.view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    placed.view.Buffer.FirstElement = 1;
    placed.view.Buffer.NumElements = count;
    placed.view.Buffer.StructureByteStride = stride;
    alignas(16) std::uint8_t token[32]{};
    auto set_view = [&](UINT64 address) {
        placed.address = address;
        Vtbl<void(WINAPI*)(void*, const D3D12_RESOURCE_DESC*, const void*, UINT64)>(f.device, 0x230)(
            f.device, &buffer, &placed, reinterpret_cast<UINT64>(token));
        std::memcpy(reinterpret_cast<void*>(f.table), token, sizeof(token));
    };
    auto reset = [&](void* pso) {
        return SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(f.list, 0x458)(f.list, f.allocator, pso, 0));
    };
    const auto copy = Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(f.list, 0x78);
    auto close = [&]() { return SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*)>(f.list, 0x48)(f.list)); };
    auto submit = [&]() {
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.queue, 0x50)(f.queue, 1, &f.list);
        return WaitQueueIdle(f.queue, f.device);
    };
    auto gpu_write = [&](UINT alias_offset, UINT upload_offset) {
        if (!reset(nullptr)) return false;
        copy(f.list, gpu_buffer.Get(), stride + probe_offset + alias_offset, f.upload, upload_offset, sizeof(UINT));
        copy(f.list, f.output, 16, f.upload, 8, sizeof(UINT));
        return close() && submit();
    };
    auto record = [&](bool verify_uav_reads = false) {
        if (!reset(pipeline.Get())) return false;
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.list, 0x100)(f.list, 1, &f.heap);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(f.list, 0x108)(f.list, f.root);
        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(f.list, 0x118)(f.list, 0, f.table);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x70)(f.list, 1, 1, 1);
        copy(f.list, f.readback, 0, f.output, 0, sizeof(UINT));
        if (verify_uav_reads) copy(f.list, f.readback, sizeof(UINT), f.output, 20, 2 * sizeof(UINT));
        return close();
    };
    auto read_output = [&](const char* label, UINT expected) {
        UINT* mapped = nullptr;
        const D3D12_RANGE range{0, sizeof(UINT)};
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(f.readback, 0x40)(
                f.readback, 0, &range, reinterpret_cast<void**>(&mapped))) || !mapped) return false;
        const UINT result = *mapped;
        const D3D12_RANGE no_write{};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(f.readback, 0x48)(f.readback, 0, &no_write);
        if (result != expected) std::fprintf(stderr, "[FAIL] Placed buffer %s GPU=%08x expected=%08x\n", label, result, expected);
        return result == expected;
    };
    auto check = [&](const char* label, UINT expected) { return submit() && read_output(label, expected); };
    if (!gpu_write(0, 8)) return false;
    set_view(gpu);
    if (!record(true) || !check("aligned native control", 42)) return false;
    UINT* result{};
    const D3D12_RANGE reads{sizeof(UINT), 3 * sizeof(UINT)}, no_writes{};
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(f.readback, 0x40)(
            f.readback, 0, &reads, reinterpret_cast<void**>(&result))) || !result) return false;
    const bool uav_reads = result[1] == 42 && result[2] == 42;
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(f.readback, 0x48)(f.readback, 0, &no_writes);
    if (!uav_reads || !gpu_write(8, 8)) return false;
    set_view(gpu + 8);
    if (!record() || !check("native alias", 42) || !gpu_write(8, 0) ||
        !record() || !check("same alias after GPU write", 99)) return false;

    auto free_memory = [](UINT* ptr) { VirtualFree(ptr, 0, MEM_RELEASE); };
    std::unique_ptr<UINT, decltype(free_memory)> cpu(
        static_cast<UINT*>(VirtualAlloc(nullptr, buffer.Width, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)), free_memory);
    if (!cpu) return false;
    auto& word = cpu.get()[(8 + stride + probe_offset) / sizeof(UINT)];
    word = 0xabcde123;
    set_view(reinterpret_cast<UINT64>(cpu.get()) + 8);
    if (!record() || !check("unregistered CPU", word) || !record()) return false;
    word = 0xd9424310;
    if (!check("same CPU source changed after Close", word) || !record()) return false;
    // Protect an interior page. A partial copy must never publish stale or partially read bytes.
    SYSTEM_INFO sys{};
    GetSystemInfo(&sys);
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<std::uint8_t*>(cpu.get()) + sys.dwPageSize,
                        sys.dwPageSize, PAGE_NOACCESS, &old) || !check("revoked CPU page", 0)) return false;
    if (!record() || !check("partially readable CPU range", 0)) return false;
    set_view(0);
    if (!record() || !check("explicit placed null", 0)) return false;
    Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(f.device, 0x90)(
        f.device, nullptr, &placed.view, f.table);
    if (!record() || !check("explicit resource null", 0)) return false;
    if (!VirtualProtect(reinterpret_cast<std::uint8_t*>(cpu.get()) + sys.dwPageSize,
                        sys.dwPageSize, old, &old)) return false;
    if (!record()) return false;
    word = 0xcafebabe;
    set_view(reinterpret_cast<UINT64>(cpu.get()) + 8);
    if (!check("descriptor changed after Close", word)) return false;
    word = 0xbad0face;
    if (!check("replayed list with updated CPU source", word)) return false;
    std::memset(reinterpret_cast<void*>(f.table), 0, sizeof(token));
    if (!check("replayed list with erased CPU descriptor", 0)) return false;

    // Two dispatches share one heap. The second root signature reaches a high
    // slot in an unbounded table. Both CPU sources must be sampled anew at submit.
    {
        constexpr UINT high_slot = 70;
        D3D12_DESCRIPTOR_RANGE1 range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1,
                                      D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0};
        D3D12_ROOT_PARAMETER1 param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {1, &range};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        root_desc.Desc_1_1 = {1, &param};
        Microsoft::WRL::ComPtr<ID3DBlob> root_bytes;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> high_root;
        if (FAILED(D3D12SerializeVersionedRootSignature(&root_desc, &root_bytes, nullptr)) ||
            FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(f.device, 0x80)(
                f.device, 0, root_bytes->GetBufferPointer(), root_bytes->GetBufferSize(), IID_PPV_ARGS(&high_root)))) return false;
        auto high_isa = isa;
        high_isa[1] = EncSmem1(125, high_slot * 32);
        high_isa[8] = EncMubuf0(28, false, false, sizeof(UINT));
        const auto high_cs = BuildFssmDxbc(ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
            {{5, 1, high_slot, 12}, {7, 1, 1, 11}},
            {{0x300, high_slot * 8, high_slot, stride, 0, 8, 4}, {0x303, 8, 1, 4, 0, 8, 4}},
            {{3, high_slot * 8, 1, high_slot, 0x0008}, {3, 8, 1, 1, 0x0008}}, high_isa, 1);
        ParsedShaderContainer parsed;
        if (!ParseShaderContainer(high_cs.data(), high_cs.size(), ShaderStage::Compute, parsed)) return false;
        const auto fixed = AnalyzeFixedTableAccess(parsed);
        if (!fixed.proven || !fixed.MayUse(0, high_slot) || fixed.MayUse(0, 9)) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC high_desc{};
        high_desc.pRootSignature = high_root.Get();
        high_desc.CS = {high_cs.data(), high_cs.size()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> high_pso;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(f.device, 0x58)(
                f.device, &high_desc, xsx::d3d::kIidID3D12PipelineState,
                reinterpret_cast<void**>(high_pso.GetAddressOf()))) || !high_pso) return false;
        std::unique_ptr<UINT, decltype(free_memory)> second(
            static_cast<UINT*>(VirtualAlloc(nullptr, buffer.Width, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)), free_memory);
        if (!second) return false;
        set_view(reinterpret_cast<UINT64>(cpu.get()) + 8);
        const auto high_dest = f.table + high_slot * UINT64(f.increment);
        if (!reset(pipeline.Get())) return false;
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.list, 0x100)(f.list, 1, &f.heap);
        const auto bind = [&](ID3D12RootSignature* root) {
            Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(f.list, 0x108)(f.list, root);
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(f.list, 0x118)(f.list, 0, f.table);
            Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x70)(f.list, 1, 1, 1);
        };
        bind(f.root);
        Vtbl<void(WINAPI*)(void*, void*)>(f.list, 0xC8)(f.list, high_pso.Get());
        bind(high_root.Get());
        copy(f.list, f.readback, 0, f.output, 0, 2 * sizeof(UINT));
        if (!close()) return false;
        placed.address = reinterpret_cast<UINT64>(second.get()) + 8;
        Vtbl<void(WINAPI*)(void*, const D3D12_RESOURCE_DESC*, const void*, UINT64)>(f.device, 0x230)(
            f.device, &buffer, &placed, reinterpret_cast<UINT64>(token));
        std::memcpy(reinterpret_cast<void*>(high_dest), token, sizeof(token));
        auto& other = second.get()[(8 + stride + probe_offset) / sizeof(UINT)];
        for (UINT pass = 1; pass <= 2; ++pass) {
            word = 0x00acea00 + pass;
            other = 0x00baca00 + pass;
            if (!submit()) return false;
            UINT* mapped{};
            const D3D12_RANGE read{0, 2 * sizeof(UINT)}, no_write{};
            if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(f.readback, 0x40)(
                    f.readback, 0, &read, reinterpret_cast<void**>(&mapped))) || !mapped) return false;
            const bool valid = mapped[0] == word && mapped[1] == other;
            if (!valid) std::fprintf(stderr, "[FAIL] Submitted address table union GPU=%08x,%08x expected=%08x,%08x\n",
                mapped[0], mapped[1], word, other);
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(f.readback, 0x48)(f.readback, 0, &no_write);
            if (!valid) return false;
        }
        // The compiled code addresses the physical heap through a root-relative
        // offset. The observed slot 70 is beyond this guest signature's 16 SRVs.
        auto dynamic_isa = isa;
        dynamic_isa[1] = EncSmem1(10, 0);
        const auto dynamic_cs = BuildFssmDxbc(ShaderStage::Compute, 11, (12u << 16) | 0x20u, {}, {},
            {{5, 1, high_slot, 12}, {7, 1, 1, 11}, {2, 0, 502, 13}},
            {{0x300, high_slot * 8, high_slot, stride, 0, 8, 4}, {0x303, 8, 1, 4, 0, 8, 4}},
            {{3, high_slot * 8, 1, high_slot, 0x0008}, {3, 8, 1, 1, 0x0008}, {0, 0, 1, 502, 0x010a}},
            dynamic_isa, 1);
        if (!ParseShaderContainer(dynamic_cs.data(), dynamic_cs.size(), ShaderStage::Compute, parsed)) return false;
        const auto dynamic_scope = AnalyzeFixedTableAccess(parsed);
        if (!dynamic_scope.ProvesSubmittedAddressReads() || dynamic_scope.proven || dynamic_scope.tables.empty() ||
            dynamic_scope.tables[0].limit != UINT32_MAX) return false;
        D3D12_COMPUTE_PIPELINE_STATE_DESC dyn_desc{};
        dyn_desc.pRootSignature = f.root;
        dyn_desc.CS = {dynamic_cs.data(), dynamic_cs.size()};
        Microsoft::WRL::ComPtr<ID3D12PipelineState> dyn_pso;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(f.device, 0x58)(
                f.device, &dyn_desc, xsx::d3d::kIidID3D12PipelineState,
                reinterpret_cast<void**>(dyn_pso.GetAddressOf()))) || !dyn_pso || !reset(dyn_pso.Get())) return false;
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.list, 0x100)(f.list, 1, &f.heap);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(f.list, 0x108)(f.list, f.root);
        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(f.list, 0x118)(f.list, 0, f.table);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x128)(f.list, 1, high_slot * 32, 0);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x70)(f.list, 1, 1, 1);
        copy(f.list, f.readback, 0, f.output, 0, sizeof(UINT));
        other = 0x3510bcaa;
        if (!close() || !check("dynamic resource-table suffix outside declared range", other)) return false;
        // A caller may explicitly overwrite the augmented root's table-base
        // constant. This recording has to use the conservative address refresh.
        constexpr UINT shifted = 7;
        const auto third_dest = high_dest + shifted * UINT64(f.increment);
        std::memcpy(reinterpret_cast<void*>(third_dest), token, sizeof(token));
        Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(f.device, 0x98)(
            f.device, f.output, nullptr, &output, f.table + (shifted + 1) * UINT64(f.increment));
        if (!reset(high_pso.Get())) return false;
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.list, 0x100)(f.list, 1, &f.heap);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(f.list, 0x108)(f.list, high_root.Get());
        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(f.list, 0x118)(f.list, 0, f.table);
        const auto heap_start = Vtbl<UINT64(WINAPI*)(void*)>(f.heap, 0x48)(f.heap);
        const UINT redirected = static_cast<UINT>((f.table - heap_start) / f.increment) + shifted;
        // This one-parameter signature is augmented with raw offsets at 1 and table bases at 2.
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x128)(f.list, 2, redirected, 0);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(f.list, 0x70)(f.list, 1, 1, 1);
        copy(f.list, f.readback, 0, f.output, sizeof(UINT), sizeof(UINT));
        other = 0xc10ccaac;
        if (!close() || !check("explicit table-base override", other)) return false;
        std::memset(reinterpret_cast<void*>(third_dest), 0, sizeof(token));
        std::memset(reinterpret_cast<void*>(high_dest), 0, sizeof(token));
        std::puts("[PASS] Submitted address SRVs at slots 0 and 70 across two root signatures, late copy and replay");
    }

    // A native descriptor heap has no guest byte mirror. Its portable API-written address
    // must survive until a submitted command actually consumes it, including a replay.
    D3D12_DESCRIPTOR_HEAP_DESC native_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    Microsoft::WRL::ComPtr<IUnknown> native_heap;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(f.device, 0x70)(
            f.device, &native_desc, xsx::d3d::kIidID3D12DescriptorHeap,
            reinterpret_cast<void**>(native_heap.GetAddressOf()))) || !native_heap) return false;
    f.heap = native_heap.Get();
    const auto cpu_handle = Vtbl<UINT64(WINAPI*)(void*)>(f.heap, 0x48)(f.heap);
    f.table = Vtbl<UINT64(WINAPI*)(void*)>(f.heap, 0x50)(f.heap);
    placed.address = reinterpret_cast<UINT64>(cpu.get()) + 8;
    Vtbl<void(WINAPI*)(void*, const D3D12_RESOURCE_DESC*, const void*, UINT64)>(f.device, 0x230)(
        f.device, &buffer, &placed, cpu_handle);
    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(f.device, 0x98)(
        f.device, f.output, nullptr, &output, cpu_handle + f.increment);
    if (!record() || !check("native heap", word) || !record()) return false;
    word = 0xe564a5da;
    if (!check("native heap source changed after Close", word)) return false;
    Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(f.device, 0x90)(
        f.device, nullptr, &placed.view, cpu_handle);
    if (!check("native heap source replaced by null at replay", 0)) return false;

    // The descriptor may outlive a change from guest CPU memory to a GPU-written native alias.
    Vtbl<void(WINAPI*)(void*, const D3D12_RESOURCE_DESC*, const void*, UINT64)>(f.device, 0x230)(
        f.device, &buffer, &placed, cpu_handle);
    D3D12_RESOURCE_DESC1 late_desc{};
    late_desc.Dimension = buffer.Dimension;
    late_desc.Width = buffer.Width;
    late_desc.Height = 1;
    late_desc.DepthOrArraySize = late_desc.MipLevels = 1;
    late_desc.SampleDesc.Count = 1;
    late_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    late_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;  // CreatePlacedResourceX uses a DEFAULT buffer.
    Microsoft::WRL::ComPtr<IUnknown> late_buffer;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT64, const D3D12_RESOURCE_DESC1*, UINT,
            const D3D12_CLEAR_VALUE*, REFIID, void**)>(f.device, 0x428)(f.device, reinterpret_cast<UINT64>(cpu.get()),
            &late_desc, 0, nullptr, xsx::d3d::kIidID3D12Resource,
            reinterpret_cast<void**>(late_buffer.GetAddressOf()))) || !late_buffer) return false;
    for (const auto [source_offset, expected] : {std::pair{8u, 42u}, std::pair{0u, 99u}}) {
        if (!reset(nullptr)) return false;
        copy(f.list, late_buffer.Get(), stride + probe_offset + 8, f.upload, source_offset, sizeof(UINT));
        if (!close() || !submit() || !record() || !check("GPU backing registered after descriptor creation", expected)) return false;
    }
    late_buffer.Reset();
    if (!check("CPU backing restored on replay", word)) return false;
    std::puts("[PASS] Placed 192-KiB buffer SRVs follow GPU writes 42->99, late registrations, CPU writes after Close and null reads");

    // The shader loads a scalar through a constant-table descriptor at byte 28.
    const std::vector<UINT> constant_isa{
        EncSmem0(2, 0, 8), EncSmem1(125, 0), EncSmem0(2, 4, 8), EncSmem1(125, 32),
        EncSmem0(8, 12, 0), EncSmem1(125, 28), EncVop1(1, 1, 12),
        EncMubuf0(28, false, false), EncMubuf1(0, 1, 1), EncSopp(1, 0)
    };
    const auto constant_shader = BuildFssmDxbc(ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
        {{2, 1, 0, 13}, {7, 1, 1, 11}}, {{0x302, 0, 0, 4, 0, 8, 4}, {0x303, 8, 1, 4, 0, 8, 4}},
        {{3, 0, 1, 0, 8}, {3, 8, 1, 1, 8}}, constant_isa, 1);
    ParsedShaderContainer constant_parsed;
    if (!ParseShaderContainer(constant_shader.data(), constant_shader.size(), ShaderStage::Compute, constant_parsed)) return false;
    const auto fixed = AnalyzeFixedTableAccess(constant_parsed);
    if (!fixed.proven || !fixed.MayUse(0, 0) || fixed.MayUse(0, 2)) return false;
    pipeline_desc.CS = {constant_shader.data(), constant_shader.size()};
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(f.device, 0x58)(
            f.device, &pipeline_desc, xsx::d3d::kIidID3D12PipelineState,
            reinterpret_cast<void**>(pipeline.ReleaseAndGetAddressOf()))) || !pipeline) return false;
    D3D12_DESCRIPTOR_HEAP_DESC scratch_desc{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1};
    Microsoft::WRL::ComPtr<IUnknown> scratch;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(f.device, 0x70)(
            f.device, &scratch_desc, xsx::d3d::kIidID3D12DescriptorHeap,
            reinterpret_cast<void**>(scratch.GetAddressOf()))) || !scratch) return false;
    const auto scratch_slot = Vtbl<UINT64(WINAPI*)(void*)>(scratch.Get(), 0x48)(scratch.Get());
    const auto create_cbv = Vtbl<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, UINT64)>(f.device, 0x88);
    auto* noise = cpu.get() + 4096;
    std::fill_n(noise, 65536 / sizeof(UINT), 0xdecaf027u);
    const D3D12_CONSTANT_BUFFER_VIEW_DESC unrelated{reinterpret_cast<UINT64>(noise), 65536};
    const auto native_table = f.table;
    for (bool placed_heap : {false, true}) {
        f.heap = placed_heap ? guest_heap : native_heap.Get();
        f.table = placed_heap ? guest_table : native_table;
        const UINT64 destination = placed_heap ? guest_table : cpu_handle;
        const D3D12_CONSTANT_BUFFER_VIEW_DESC constant{reinterpret_cast<UINT64>(cpu.get()), 256};
        Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(f.device, 0x98)(
            f.device, f.output, nullptr, &output, destination + f.increment);
        if (placed_heap) {
            create_cbv(f.device, &constant, scratch_slot);
            Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(f.device, 0xC0)(
                f.device, 1, destination, scratch_slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            create_cbv(f.device, &constant, destination);
        }
        auto& value = cpu.get()[7];
        value = 0x11aa0101;
        if (!record()) return false;
        value = 0x22bb0202;
        if (!check("constant edited before submit", value)) return false;
        value = 0x33cc0303;
        if (!check("constant edited before replay", value)) return false;
        Microsoft::WRL::ComPtr<ID3D12Fence> gate;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**)>(f.device, 0x120)(
                f.device, 0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
            FAILED(Vtbl<HRESULT(WINAPI*)(void*, void*, UINT64)>(f.queue, 0x88)(f.queue, gate.Get(), 1))) return false;
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(f.queue, 0x50)(f.queue, 1, &f.list);
        for (unsigned i = 0; i < 513; ++i) create_cbv(f.device, &unrelated, scratch_slot);
        if (FAILED(gate->Signal(1)) || !WaitQueueIdle(f.queue, f.device) ||
            !read_output("unchanged in-flight constant while another heap creates CBVs", value)) return false;
        DWORD previous{};
        if (!VirtualProtect(cpu.get(), sys.dwPageSize, PAGE_NOACCESS, &previous)) return false;
        const bool unreadable_was_null = check("unreadable constant on replay", 0);
        if (!VirtualProtect(cpu.get(), sys.dwPageSize, previous, &previous) || !unreadable_was_null ||
            !check("readable constant restored on replay", value)) return false;
        const D3D12_CONSTANT_BUFFER_VIEW_DESC native_constant{gpu, 256};
        create_cbv(f.device, &native_constant, destination);
        for (const auto [offset, expected] : {std::pair{8u, 42u}, std::pair{0u, 99u}}) {
            if (!reset(nullptr)) return false;
            copy(f.list, gpu_buffer.Get(), 28, f.upload, offset, sizeof(UINT));
            if (!close() || !submit() || !record() || !check("native GPU-produced constant", expected)) return false;
        }
    }
    std::puts("[PASS] Placed and ordinary constant tables retain in-flight data, refresh on replay, and read native GPU writes");

    // Seed the DEFAULT buffer on the GPU. Its private CPU shadow has different
    // bytes, so an over-wide shadow upload is visible in the GPU readback.
    std::array<std::uint8_t, 256> expected_bytes{};
    const D3D12_RANGE empty{0, 0}, middle{65, 129}, first{0, 1}, last{255, 256}, all{0, 256};
    const D3D12_RANGE* writes[]{&middle, &empty, &first, &last, nullptr};
    auto copy_bytes = [&](void* to, void* from) {
        if (!reset(nullptr)) return false;
        copy(f.list, to, 0, from, 0, expected_bytes.size());
        return close() && submit();
    };
    auto* upload = static_cast<ID3D12Resource*>(f.upload);
    auto* target = static_cast<ID3D12Resource*>(f.output);
    auto* readback = static_cast<ID3D12Resource*>(f.readback);
    for (const auto* written : writes) {
        for (size_t i = 0; i < expected_bytes.size(); ++i) expected_bytes[i] = static_cast<std::uint8_t>(17 + i);
        void* mapped = nullptr;
        if (FAILED(upload->Map(0, &empty, &mapped))) return false;
        std::memcpy(mapped, expected_bytes.data(), expected_bytes.size());
        upload->Unmap(0, nullptr);
        if (!copy_bytes(target, upload) || FAILED(target->Map(0, &empty, &mapped))) return false;
        const auto range = written ? *written : all;
        for (size_t i = range.Begin; i < range.End; ++i) {
            expected_bytes[i] ^= 0xA7;
            static_cast<std::uint8_t*>(mapped)[i] = expected_bytes[i];
        }
        target->Unmap(0, written);
        if (!copy_bytes(readback, target) || FAILED(readback->Map(0, &all, &mapped))) return false;
        const bool exact = std::memcmp(mapped, expected_bytes.data(), expected_bytes.size()) == 0;
        readback->Unmap(0, &empty);
        if (!exact) {
            std::fprintf(stderr, "[FAIL] DEFAULT buffer Unmap [%zu,%zu) damaged GPU bytes\n", range.Begin, range.End);
            return false;
        }
    }
    std::puts("[PASS] DEFAULT buffer Unmap preserves GPU bytes outside empty, partial and one-byte ranges; full writes match");
    return true;
}

struct PlacedHeapDescExt {
    D3D12_DESCRIPTOR_HEAP_DESC base;
    std::uint64_t placed_va;
    std::uint64_t placed_bytes;
};

bool TestMrtArraySlices(void* device, xsx::d3d::IXsxD3D12Diagnostics* diag,
                        void* queue, void* alloc, void* command_list) {
    using Microsoft::WRL::ComPtr;
    auto* native = diag->GetNativeDevice();
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr UINT columns = 6;
    const std::string hlsl = R"(
        float4 vs(uint i : SV_VertexID) : SV_Position {
            return float4(float2((i << 1) & 2, i & 2) * float2(2, -2) + float2(-1, 1), 0, 1);
        }
        struct Outputs { float4 red : SV_Target0; float4 green : SV_Target1; float4 yellow : SV_Target2; };
        Outputs ps() { Outputs o = {float4(0.25,0,0,1), float4(0,0.25,0,1), float4(0.25,0.25,0,1)}; return o; }
    )";
    const auto vs = CompileHlslToSignedDxil(hlsl, "vs", ShaderStage::Vertex, 0);
    const auto ps = CompileHlslToSignedDxil(hlsl, "ps", ShaderStage::Pixel, 0);
    if (!vs.success || !ps.success) return false;
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC root_desc{};
    root_desc.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3D12RootSignature> root;
    if (FAILED(D3D12SerializeVersionedRootSignature(&root_desc, &blob, nullptr)) ||
        FAILED(native->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)))) return false;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc{};
    pso_desc.pRootSignature = root.Get();
    pso_desc.VS = {vs.bytecode.data(), vs.bytecode.size()};
    pso_desc.PS = {ps.bytecode.data(), ps.bytecode.size()};
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    auto& blend = pso_desc.BlendState.RenderTarget[0];
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_ZERO;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.LogicOp = D3D12_LOGIC_OP_NOOP;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = UINT_MAX;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 3;
    std::fill_n(pso_desc.RTVFormats, 3, format);
    pso_desc.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(native->CreateGraphicsPipelineState(&pso_desc, IID_PPV_ARGS(&pso)))) return false;

    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = columns; desc.Height = 1; desc.DepthOrArraySize = 3; desc.MipLevels = 1;
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    const bool can_cast = SUCCEEDED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) &&
                          options.CastingFullyTypedFormatSupported;
    desc.Format = can_cast ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : format;
    desc.SampleDesc.Count = 1; desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES props{};
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    props.Type = D3D12_HEAP_TYPE_DEFAULT;
    ComPtr<ID3D12Resource> texture, readback;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
            D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(device, 0xd8)(
            device, &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            xsx::d3d::kIidID3D12Resource, reinterpret_cast<void**>(texture.GetAddressOf())))) return false;
    auto* actual = diag->UnwrapResourceNative(texture.Get());
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprints[3]{};
    UINT64 size{};
    native->GetCopyableFootprints(&desc, 0, 3, 0, footprints, nullptr, nullptr, &size);
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.Width = size; desc.DepthOrArraySize = 1; desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE; props.Type = D3D12_HEAP_TYPE_READBACK;
    if (FAILED(native->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&readback)))) return false;
    PlacedHeapDescExt heap_desc{};
    heap_desc.base = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    ComPtr<ID3D12DescriptorHeap> heap;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(device, 0x70)(
            device, &heap_desc.base, xsx::d3d::kIidID3D12DescriptorHeap, reinterpret_cast<void**>(heap.GetAddressOf())))) return false;
    const SIZE_T start = Vtbl<UINT64(WINAPI*)(void*)>(heap.Get(), 0x48)(heap.Get());
    const UINT stride = native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    auto handle = [&](UINT i) { return D3D12_CPU_DESCRIPTOR_HANDLE{start + SIZE_T(i) * stride}; };
    const auto create = Vtbl<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, UINT64)>(device, 0xa0);
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = format; view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY; view.Texture2DArray.ArraySize = 1;
    for (UINT i = 0; i < 3; ++i) {
        view.Texture2DArray.FirstArraySlice = i;
        create(device, texture.Get(), &view, handle(i).ptr);
    }
    view.Texture2DArray.FirstArraySlice = 0;
    create(device, texture.Get(), &view, handle(6).ptr); // Different RTV descriptor covering slice zero again.
    const auto from = handle(0), to = handle(3);
    const UINT two = 2;
    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, UINT,
        const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*, D3D12_DESCRIPTOR_HEAP_TYPE)>(device, 0xb8)(
        device, 1, &to, &two, 1, &from, &two, heap_desc.base.Type);
    Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(device, 0xc0)(
        device, 1, handle(5).ptr, handle(2).ptr, heap_desc.base.Type);
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(command_list, 0x458)(command_list, alloc, nullptr, 0))) return false;
    auto* list = diag->UnwrapCommandListNative(command_list);
    auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {texture.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after};
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(command_list, 0xd0)(command_list, 1, &barrier);
    };
    transition(D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const FLOAT blue[] = {0,0,1,1};
    for (UINT i = 0; i < 3; ++i) list->ClearRenderTargetView(handle(i), blue, 0, nullptr);
    list->SetGraphicsRootSignature(root.Get()); list->SetPipelineState(pso.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_VIEWPORT vp{0, 0, FLOAT(columns), 1, 0, 1};
    list->RSSetViewports(1, &vp);
    const std::array<std::array<UINT,3>,columns> cases{{
        {0,1,2}, {0,1,2}, {3,4,5}, {7,1,2}, {0,6,2}, {0,7,2}
    }};
    for (UINT i = 0; i < columns; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE targets[]{handle(cases[i][0]), handle(cases[i][1]), handle(cases[i][2])};
        const D3D12_RECT sc{LONG(i),0,LONG(i+1),1};
        list->RSSetScissorRects(1, &sc);
        if (i == 0) list->OMSetRenderTargets(3, targets, FALSE, nullptr);
        else Vtbl<void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*)>(
            command_list, 0x190)(command_list, 3, targets, i == 2, nullptr);
        list->DrawInstanced(3, 1, 0, 0);
    }
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    for (UINT i = 0; i < 3; ++i) {
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = actual; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; src.SubresourceIndex = i;
        dst.pResource = readback.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = footprints[i];
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*)>(command_list, 0x48)(command_list))) return false;
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(queue, 0x50)(queue, 1, &command_list);
    if (!WaitQueueIdle(queue, device)) return false;
    const D3D12_RANGE bytes{0, SIZE_T(size)};
    BYTE* data{};
    if (FAILED(readback->Map(0, &bytes, reinterpret_cast<void**>(&data)))) return false;
    bool ok = true;
    constexpr UINT colors[] = {0xff000040u,0xff004000u,0xff004040u};
    for (UINT i = 0; i < columns; ++i) for (UINT j = 0; j < 3; ++j) {
        const bool skipped = (i == 3 && j == 0) || (i >= 4 && j == 1);
        UINT value{};
        std::memcpy(&value, data + footprints[j].Offset + i * sizeof(UINT), sizeof(value));
        if (value != (skipped ? 0xffff0000u : colors[j])) {
            std::fprintf(stderr, "[FAIL] MRT column %u slice %u returned %08x\n", i, j, value); ok = false;
        }
    }
    const D3D12_RANGE none{};
    readback->Unmap(0, &none);
    if (ok) std::puts("[PASS] Separate MRT subresources, copied RTVs, overlaps and rejected output slots");
    return ok;
}

} // namespace

bool TestPkt19DescriptorIndexAndWriteWatch() {
    if (!TestRawUavLoadClass() || !TestImageUavLoadClass()) return false;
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
    // CreateCommandListX(pDesc, pCommandAllocator, pInitialState, riid, ppCommandList) returns an open list.
    Vtbl<HRESULT(WINAPI*)(void*, const xsx::d3d::D3D12XBOX_COMMAND_LIST_DESC*, void*, void*, REFIID, void**)>(dev, 0x248)(
        dev, &xcld, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);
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
    // The view starts eight bytes into the real allocation. An uncorrected
    // round-down reads 99 in compute and 0 in the graphics shader.
    sb_map[0] = 99;
    sb_map[2] = 42;
    sb_map[10] = BitsF32(0.75f);
    sb_map[15] = 0x7fff8000u;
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
    // A byte-stride V# addresses this 64-byte range. The shader's reflected
    // structure independently specifies its 16-byte indexed access.
    EncodeGfx10VSharp(va_sb + 8u, 1u, 64u, DXGI_FORMAT_UNKNOWN, false, v_sb);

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
    auto* sampler3 = samp_mem + 3u * kXboxSampStride;
    std::memcpy(sampler3, s_pt, sizeof(s_pt));
    Vtbl<void(WINAPI*)(void*, const D3D12_SAMPLER_DESC*, UINT64)>(dev, 0xb0)(
        dev, &sd_lin, reinterpret_cast<UINT64>(sampler3));

    // 4. Echte Spiel-RootSignature via D3D12SerializeVersionedRootSignature + Dev_CreateRootSignature (+0x80)
    //    Param 0 = DescriptorTable (SRV t0..t15, space1)
    // The same console parameter can use a different HLSL register in the live root signature.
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
    rparams[1].Constants.ShaderRegister = 502u;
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

    struct DrawTable { void* heap; std::uint64_t guest; };
    const DrawTable original_table{cbv_heap, reinterpret_cast<std::uint64_t>(cbv_mem) + UINT64(kTableBaseSlot) * cbv_incr};
    auto run_draw_and_read = [&](std::uint32_t samp_slot, std::uint32_t dyn_tex_off, std::uint32_t& out_rgba,
                                 const std::function<void()>& before_submit = {}, void* next_heap = nullptr,
                                 const DrawTable* replacement = nullptr) -> bool {
        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, gpso, 0u);
        const auto& table = replacement ? *replacement : original_table;
        void* heaps[2] = {table.heap, samp_heap};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 2u, heaps);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x110)(cl, game_rs);

        // Uebergebe PLACED-CPU-VA fuer Slot 68000 (wie RAGE auf Xbox!)
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t)>(cl, 0x120)(cl, 0u, table.guest);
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

        if (next_heap) Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 1u, &next_heap);
        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        if (before_submit) before_submit();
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

    // Both old heaps are referenced by a recorded draw. Replace the active heaps,
    // close the list, and then publish a new texture and sampler by raw CPU copy.
    D3D12_DESCRIPTOR_HEAP_DESC other_desc{};
    other_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    other_desc.NumDescriptors = 1;
    other_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ID3D12DescriptorHeap* other_heap = nullptr;
    if (FAILED(diag->GetNativeDevice()->CreateDescriptorHeap(&other_desc, IID_PPV_ARGS(&other_heap)))) return false;
    diag->ResetPlacedHeapWatchTelemetry();
    std::uint32_t late_pixel = 0;
    const auto publish = [&] {
        std::memcpy(cbv_mem + (kTableBaseSlot + 5u) * cbv_incr, t_b, sizeof(t_b));
        std::memcpy(samp_mem + 3u * kXboxSampStride, s_pt, sizeof(s_pt));
    };
    const bool late_draw = run_draw_and_read(3u, 5u, late_pixel, publish, other_heap);
    other_heap->Release();
    xsx::d3d::XsxPlacedHeapWatchTelemetry ww_late{};
    diag->GetPlacedHeapWatchTelemetry(&ww_late);
    if (!late_draw || (late_pixel & 0xffffff00u) != (px1 & 0xffffff00u) ||
        (late_pixel & 0xffu) != (px_pt & 0xffu) || ww_late.descriptors_materialized != 2 ||
        ww_late.dirty_pages_observed != 2 || ww_late.fallback_scans != 0) {
        std::fprintf(stderr, "[FAIL] Late volatile texture/sampler: pixel=%08x dirty=%llu materialized=%llu\n",
                     late_pixel, ww_late.dirty_pages_observed, ww_late.descriptors_materialized);
        return false;
    }
    std::memcpy(cbv_mem + (kTableBaseSlot + 5u) * cbv_incr, t_c, sizeof(t_c));
    std::memcpy(samp_mem + 3u * kXboxSampStride, s_lin, sizeof(s_lin));

    // A pagefile mapping cannot report WriteWatch pages. Its logical tail projects
    // into the upper half of the native heap without disturbing persistent lower
    // bindless slots or clobbering recorded in-ring staged constants / alias plans.
    constexpr UINT guest_descriptor_stride = 32;
    constexpr UINT native_cap = 1000000;
    constexpr UINT tail = native_cap + 3;
    auto mapped_desc = cbv_hd;
    mapped_desc.base.NumDescriptors = tail + 32;
    const auto mapped_bytes = SIZE_T(mapped_desc.base.NumDescriptors) * guest_descriptor_stride;
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(mapped_bytes), nullptr);
    if (!mapping) return false;
    auto* mapped = static_cast<std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, mapped_bytes));
    CloseHandle(mapping);
    if (!mapped) return false;
    mapped_desc.placed_va = reinterpret_cast<UINT64>(mapped);
    mapped_desc.placed_bytes = mapped_bytes;
    char prev_max_cbv[32]{};
    const bool had_max_cbv = GetEnvironmentVariableA("XSX_MAX_CBV_HEAP_DESCRIPTORS", prev_max_cbv, sizeof(prev_max_cbv)) > 0;
    if (!had_max_cbv) SetEnvironmentVariableA("XSX_MAX_CBV_HEAP_DESCRIPTORS", "1000000");
    void* folded_heap = nullptr;
    const auto heap_hr = Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &mapped_desc.base, xsx::d3d::kIidID3D12DescriptorHeap, &folded_heap);
    if (!had_max_cbv) SetEnvironmentVariableA("XSX_MAX_CBV_HEAP_DESCRIPTORS", nullptr);
    if (FAILED(heap_hr) || !folded_heap) { UnmapViewOfFile(mapped); return false; }

    // Populate persistent lower slots [3..8] (which previously aliased with tail = 1,000,003 under % 1,000,000)
    auto* low_bytes = mapped + SIZE_T(3) * guest_descriptor_stride;
    std::memcpy(low_bytes, t_a, sizeof(t_a));
    std::memcpy(low_bytes + 2 * guest_descriptor_stride, v_sb, sizeof(v_sb));
    std::memcpy(low_bytes + 5 * guest_descriptor_stride, t_c, sizeof(t_c)); // Blue in persistent lower slot 8

    auto* tail_bytes = mapped + SIZE_T(tail) * guest_descriptor_stride;
    std::memcpy(tail_bytes, t_a, sizeof(t_a));
    std::memcpy(tail_bytes + 2 * guest_descriptor_stride, v_sb, sizeof(v_sb));
    std::memcpy(tail_bytes + 5 * guest_descriptor_stride, t_b, sizeof(t_b)); // Green in folded slot 1,000,008
    const DrawTable low_table{folded_heap, reinterpret_cast<UINT64>(low_bytes)};
    const DrawTable folded_table{folded_heap, reinterpret_cast<UINT64>(tail_bytes)};
    std::uint32_t low_preserved = 0, folded_initial_green = 0, folded_blue = 0, folded_green = 0;
    diag->ResetPlacedHeapWatchTelemetry();
    bool folded_ok = run_draw_and_read(3, 5, folded_initial_green, {}, nullptr, &folded_table)
        && run_draw_and_read(3, 5, low_preserved, {}, nullptr, &low_table)
        && run_draw_and_read(3, 5, folded_blue,
            [&] { std::memcpy(tail_bytes + 5 * guest_descriptor_stride, t_c, sizeof(t_c)); }, nullptr, &folded_table)
        && run_draw_and_read(3, 5, folded_green,
            [&] { std::memcpy(tail_bytes + 5 * guest_descriptor_stride, t_b, sizeof(t_b)); }, nullptr, &folded_table);
    if (!folded_ok || folded_initial_green != px1 || low_preserved != px2 ||
        folded_blue != px2 || folded_green != px1) {
        std::fprintf(stderr,
                     "[FAIL] Folded heap prefix/tail isolation: init_green=%08x low_blue=%08x blue=%08x green=%08x\n",
                     folded_initial_green, low_preserved, folded_blue, folded_green);
        Vtbl<ULONG(WINAPI*)(void*)>(folded_heap, 0x10)(folded_heap);
        UnmapViewOfFile(mapped);
        return false;
    }

    // Verify in-ring staged constant + ExecuteIndirect ComputeAliasPlan::Current() at slot >= 1,000,000
    // across an intervening full-heap sync (reproducing step3g CS_BatchCullBatchCSMeshlets submit).
    {
        constexpr UINT64 kRingOffsetBytes = 0x1E00000ULL; // 983,040 * 32B (64-KiB aligned inside mapped)
        const UINT64 ring_buf_va = reinterpret_cast<UINT64>(mapped) + kRingOffsetBytes;
        D3D12_RESOURCE_DESC1 ring_d1{};
        ring_d1.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        ring_d1.Width = 65536ULL;
        ring_d1.Height = 1u;
        ring_d1.DepthOrArraySize = 1u;
        ring_d1.MipLevels = 1u;
        ring_d1.SampleDesc = {1u, 0u};
        ring_d1.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ring_d1.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        void* ring_buf = nullptr;
        bool ring_alias_ok = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT64, const D3D12_RESOURCE_DESC1*, UINT,
                                                             const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0x428)(
            dev, ring_buf_va, &ring_d1, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &ring_buf)) && ring_buf;

        D3D12_RESOURCE_DESC up_rd = rb_rd;
        up_rd.Width = 1024u;
        void* ind_up = nullptr;
        if (ring_alias_ok) {
            ring_alias_ok = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                            const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                            const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                dev, &up_hp, D3D12_HEAP_FLAG_NONE, &up_rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, xsx::d3d::kIidID3D12Resource, &ind_up)) && ind_up;
        }

        // Compute shader: reads scalar dword[7] from CBV at table 0 slot 0, writes to Raw UAV at table 0 slot 1
        D3D12_DESCRIPTOR_RANGE1 ind_ranges[2]{
            {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 1u, 0u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u},
            {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 1u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1u},
        };
        D3D12_ROOT_PARAMETER1 ind_param{};
        ind_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        ind_param.DescriptorTable = {2u, ind_ranges};
        ind_param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC ind_vrs{};
        ind_vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        ind_vrs.Desc_1_1 = {1u, &ind_param};
        Microsoft::WRL::ComPtr<ID3DBlob> ind_rsb;
        Microsoft::WRL::ComPtr<ID3D12RootSignature> ind_rs;
        if (ring_alias_ok) {
            ring_alias_ok = SUCCEEDED(D3D12SerializeVersionedRootSignature(&ind_vrs, &ind_rsb, nullptr)) &&
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                    dev, 0u, ind_rsb->GetBufferPointer(), ind_rsb->GetBufferSize(), IID_PPV_ARGS(&ind_rs))) && ind_rs;
        }
        const std::vector<std::uint32_t> ind_cs_isa{
            EncSmem0(2u, 0u, 8u), EncSmem1(125u, 0u),
            EncSmem0(2u, 4u, 8u), EncSmem1(125u, 32u),
            EncSmem0(8u, 12u, 0u), EncSmem1(125u, 28u),
            EncVop1(1u, 1u, 12u),
            EncMubuf0(28u, false, false), EncMubuf1(0u, 1u, 1u),
            EncSopp(1u, 0)
        };
        const auto ind_cs_dxbc = BuildFssmDxbc(
            ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
            {{2u, 1u, 0u, 13u}, {7u, 1u, 1u, 11u}},
            {{0x302u, 0u, 0u, 4u, 0u, 8u, 4u}, {0x303u, 8u, 1u, 4u, 0u, 8u, 4u}},
            {{3u, 0u, 1u, 0u, 8u}, {3u, 8u, 1u, 1u, 8u}}, ind_cs_isa, 1u);
        D3D12_COMPUTE_PIPELINE_STATE_DESC ind_cpso_desc{};
        ind_cpso_desc.pRootSignature = ind_rs.Get();
        ind_cpso_desc.CS = {ind_cs_dxbc.data(), ind_cs_dxbc.size()};
        void* ind_cpso = nullptr;
        if (ring_alias_ok) {
            ring_alias_ok = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
                dev, 0x58)(dev, &ind_cpso_desc, xsx::d3d::kIidID3D12PipelineState, &ind_cpso)) && ind_cpso;
        }
        D3D12_INDIRECT_ARGUMENT_DESC disp_arg{};
        disp_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sig_desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1u, &disp_arg, 0u};
        Microsoft::WRL::ComPtr<ID3D12CommandSignature> disp_sig;
        if (ring_alias_ok) {
            ring_alias_ok = SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*,
                                                            ID3D12RootSignature*, REFIID, void**)>(dev, 0x148)(
                dev, &sig_desc, nullptr, IID_PPV_ARGS(&disp_sig))) && disp_sig;
        }

        void* worker_alloc = nullptr;
        void* worker_cl = nullptr;
        void* worker_alloc_2 = nullptr;
        void* worker_cl_2 = nullptr;
        if (ring_alias_ok) {
            ring_alias_ok =
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                    dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &worker_alloc)) &&
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                    dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, worker_alloc, nullptr,
                    xsx::d3d::kIidID3D12GraphicsCommandList, &worker_cl)) &&
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl)) &&
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                    dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &worker_alloc_2)) &&
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**)>(dev, 0x60)(
                    dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, worker_alloc_2, nullptr,
                    xsx::d3d::kIidID3D12GraphicsCommandList, &worker_cl_2)) &&
                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl_2, 0x48)(worker_cl_2));
        }

        std::uint32_t got_ring_word = 0u;
        constexpr std::uint32_t kExpectedRingWord = 0x778899AAu;
        // The GPU reads ring constants at execution; the write after recording must be visible.
        constexpr std::uint32_t kSubmittedRingWord = 0xDEAD0BADu;
        if (ring_alias_ok) {
            // Seed GPU ring_buf: byte 28 = 0 (so GPU buffer differs from CPU ring), byte 512 = Dispatch(1,1,1), byte 1024 = 0
            std::uint8_t* up_ptr = nullptr;
            Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(ind_up, 0x40)(
                ind_up, 0u, nullptr, reinterpret_cast<void**>(&up_ptr));
            std::memset(up_ptr, 0, 1024u);
            const D3D12_DISPATCH_ARGUMENTS dargs{1u, 1u, 1u};
            std::memcpy(up_ptr + 512u, &dargs, sizeof(dargs));
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(ind_up, 0x48)(ind_up, 0u, nullptr);

            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(
                cl, ring_buf, 0ULL, ind_up, 0ULL, 1024ULL);
            D3D12_RESOURCE_BARRIER to_ind{};
            to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                 D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cl, 0xD0)(cl, 1u, &to_ind);
            Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            void* seed_lists[1] = {cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, seed_lists);
            WaitQueueIdle(q, dev);

            // Populate folded table at slot 1,000,016 (above 1M!)
            const UINT64 tail_cs_table = reinterpret_cast<UINT64>(mapped) + SIZE_T(native_cap + 16u) * guest_descriptor_stride;
            const UINT64 gpu_tail_cs_table = Vtbl<UINT64(WINAPI*)(void*)>(folded_heap, 0x50)(folded_heap)
                                           + UINT64(native_cap + 16u) * cbv_incr;
            auto* cpu_ring_words = reinterpret_cast<std::uint32_t*>(mapped + kRingOffsetBytes);
            std::memset(cpu_ring_words, 0, 256u);
            cpu_ring_words[7] = kExpectedRingWord;

            const D3D12_CONSTANT_BUFFER_VIEW_DESC ring_cbv{ring_buf_va, 256u};
            Vtbl<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, UINT64)>(dev, 0x88)(
                dev, &ring_cbv, tail_cs_table);
            const D3D12_CONSTANT_BUFFER_VIEW_DESC neighbor_cbv{ring_buf_va + 256u, 256u};
            Vtbl<void(WINAPI*)(void*, const D3D12_CONSTANT_BUFFER_VIEW_DESC*, UINT64)>(dev, 0x88)(
                dev, &neighbor_cbv, tail_cs_table + 2u * guest_descriptor_stride);

            D3D12_UNORDERED_ACCESS_VIEW_DESC ring_uav{};
            ring_uav.Format = DXGI_FORMAT_R32_TYPELESS;
            ring_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ring_uav.Buffer.FirstElement = 1024u / 4u;
            ring_uav.Buffer.NumElements = 16u;
            ring_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                dev, ring_buf, nullptr, &ring_uav, tail_cs_table + guest_descriptor_stride);
            Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                dev, ring_buf, nullptr, &ring_uav, tail_cs_table + 3u * guest_descriptor_stride);

            // Record worker list before intervening heap sync, including a subsequent table bind + re-bind
            // on the same command list (step3i L3175 repro) AND a second concurrent worker list staging
            // the same constant at a different upload offset in the same ExecuteCommandLists batch.
            Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, ind_cpso, 0u);
            void* wh[1] = {folded_heap};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
            Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, ind_rs.Get());
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, gpu_tail_cs_table);
            Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, gpu_tail_cs_table + 2u * cbv_incr);
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, gpu_tail_cs_table);
            D3D12_RESOURCE_BARRIER uav_to_src{};
            uav_to_src.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                     D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                worker_cl, rb_buf, 0ULL, ring_buf, 1024ULL, sizeof(std::uint32_t));
            Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

            Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc_2, 0x40)(worker_alloc_2);
            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl_2, 0x458)(worker_cl_2, worker_alloc_2, ind_cpso, 0u);
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl_2, 0x100)(worker_cl_2, 1u, wh);
            Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl_2, 0x108)(worker_cl_2, ind_rs.Get());
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl_2, 0x118)(worker_cl_2, 0u, tail_cs_table + 2u * guest_descriptor_stride);
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl_2, 0x118)(worker_cl_2, 0u, tail_cs_table);
            Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl_2, 0x48)(worker_cl_2);

            // Mutate CPU ring constant after recording, populate colliding preimage at slot 500,016,
            // and submit BOTH an unbounded table below 500,016 AND an explicit table at 500,016
            // before submitting worker_cl (exact step3h CS_Prop_BatchCull + folded collision repro).
            cpu_ring_words[7] = kSubmittedRingWord;
            const UINT64 colliding_preimage = reinterpret_cast<UINT64>(mapped) + SIZE_T(native_cap / 2u + 16u) * guest_descriptor_stride;
            std::memcpy(reinterpret_cast<void*>(colliding_preimage), t_c, sizeof(t_c));
            std::memcpy(reinterpret_cast<void*>(colliding_preimage + guest_descriptor_stride), t_b, sizeof(t_b));

            D3D12_DESCRIPTOR_RANGE1 unb_rng{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0u, 1u,
                                            D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u};
            D3D12_ROOT_PARAMETER1 unb_param{};
            unb_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            unb_param.DescriptorTable = {1u, &unb_rng};
            unb_param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_VERSIONED_ROOT_SIGNATURE_DESC unb_vrs{};
            unb_vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
            unb_vrs.Desc_1_1 = {1u, &unb_param};
            Microsoft::WRL::ComPtr<ID3DBlob> unb_rsb;
            Microsoft::WRL::ComPtr<ID3D12RootSignature> unb_rs;
            if (SUCCEEDED(D3D12SerializeVersionedRootSignature(&unb_vrs, &unb_rsb, nullptr))) {
                Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                    dev, 0u, unb_rsb->GetBufferPointer(), unb_rsb->GetBufferSize(), IID_PPV_ARGS(&unb_rs));
            }
            Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, ind_cpso, 0u);
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 1u, wh);
            if (unb_rs) {
                Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, unb_rs.Get());
                Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(cl, 0x118)(
                    cl, 0u, reinterpret_cast<UINT64>(mapped) + SIZE_T(native_cap / 2u - 64u) * guest_descriptor_stride);
            }
            Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, ind_rs.Get());
            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(cl, 0x118)(cl, 0u, colliding_preimage);
            Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, seed_lists);
            WaitQueueIdle(q, dev);

            // Submit worker lists together: worker_cl_2 leaves its offset=256 upload in slot 500,016 while
            // worker_cl recorded offset=0. Both recorded 0x778899AA; submission refreshes both copies to
            // 0xDEAD0BAD, so they pass SameLiveBytes and the GPU reads the submitted value.
            void* wlists[2] = {worker_cl, worker_cl_2};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 2u, wlists);
            WaitQueueIdle(q, dev);

            std::uint32_t* rb_words = nullptr;
            if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                    rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                got_ring_word = rb_words[0];
                rb_words[0] = 0xCAFE0000u;
                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
            }

            // Counter-probe: when XSX_COMPUTE_BUFFER_ALIASES is active with XSX_STOP_BEFORE_TRACED_SUBMIT=1,
            // two lists that recorded DIFFERENT bytes for the same guest constant are refreshed to the bytes
            // present at submission. Both copies then agree, and the GPU reads the submitted value.
            char alias_env[16]{};
            char stop_env[16]{};
            if (GetEnvironmentVariableA("XSX_COMPUTE_BUFFER_ALIASES", alias_env, sizeof(alias_env)) > 0 &&
                (!std::strcmp(alias_env, "auto") || !std::strcmp(alias_env, "snapshot")) &&
                GetEnvironmentVariableA("XSX_STOP_BEFORE_TRACED_SUBMIT", stop_env, sizeof(stop_env)) > 0 &&
                stop_env[0] == '1') {
                cpu_ring_words[7] = 0x11112222u;
                Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, ind_cpso, 0u);
                Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, ind_rs.Get());
                Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, tail_cs_table);
                D3D12_RESOURCE_BARRIER src_to_ind{};
                src_to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                         D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_ind);
                Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                    worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                    worker_cl, rb_buf, 0ULL, ring_buf, 1024ULL, sizeof(std::uint32_t));
                Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                cpu_ring_words[7] = 0x33334444u;
                Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc_2, 0x40)(worker_alloc_2);
                Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl_2, 0x458)(worker_cl_2, worker_alloc_2, ind_cpso, 0u);
                Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl_2, 0x100)(worker_cl_2, 1u, wh);
                Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl_2, 0x108)(worker_cl_2, ind_rs.Get());
                Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl_2, 0x118)(worker_cl_2, 0u, tail_cs_table);
                Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl_2, 0x48)(worker_cl_2);

                void* bad_lists[2] = {worker_cl, worker_cl_2};
                Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 2u, bad_lists);
                WaitQueueIdle(q, dev);

                std::uint32_t probe_after = 0u;
                if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                        rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                    probe_after = rb_words[0];
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                }
                if (probe_after != 0x33334444u) {
                    std::fprintf(stderr, "[FAIL] Counter-probe failed: submitted ring bytes not executed (got=0x%08x)\n",
                                 probe_after);
                    ring_alias_ok = false;
                }
            }

            // Canonical typed null buffer SRVs (pResource == nullptr, Format == R32_UINT, NumElements == 0 or > 0,
            // reproducing step3j CS_UpdateParticles 0x100000004 / 0x100000042) bound to a ByteAddressBuffer /
            // StructuredBuffer (expected_kind=11) slot in ExecuteIndirect must pass PlanComputeAliases, execute
            // scalar + vector loads cleanly as zero on GPU/WARP, and still reject non-null kind mismatches.
            if (ring_alias_ok) {
                D3D12_DESCRIPTOR_RANGE1 srv_ind_ranges[2]{
                    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u},
                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 1u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1u},
                };
                D3D12_ROOT_PARAMETER1 srv_ind_param{};
                srv_ind_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                srv_ind_param.DescriptorTable = {2u, srv_ind_ranges};
                srv_ind_param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                D3D12_VERSIONED_ROOT_SIGNATURE_DESC srv_ind_vrs{};
                srv_ind_vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
                srv_ind_vrs.Desc_1_1 = {1u, &srv_ind_param};
                Microsoft::WRL::ComPtr<ID3DBlob> srv_ind_rsb;
                Microsoft::WRL::ComPtr<ID3D12RootSignature> srv_ind_rs;
                bool null_srv_alias_ok =
                    SUCCEEDED(D3D12SerializeVersionedRootSignature(&srv_ind_vrs, &srv_ind_rsb, nullptr)) &&
                    SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                        dev, 0u, srv_ind_rsb->GetBufferPointer(), srv_ind_rsb->GetBufferSize(), IID_PPV_ARGS(&srv_ind_rs))) &&
                    srv_ind_rs;

                // Loads scalar dword[4] via s_buffer_load_dword AND vector dword[0] via buffer_load_dword from t0 (kind=11),
                // adds 0x55AA1234u, and stores to u1 (ring_buf+1024, aliasing indirect dispatch args at ring_buf+512).
                const std::vector<std::uint32_t> null_srv_isa{
                    EncSmem0(2u, 0u, 8u), EncSmem1(125u, 0u),
                    EncSmem0(2u, 4u, 8u), EncSmem1(125u, 32u),
                    EncSmem0(8u, 12u, 0u), EncSmem1(125u, 16u),
                    EncVop1(1u, 0u, 128u),
                    EncMubuf0(12u, true, false, 0u), EncMubuf1(0u, 2u, 0u),
                    EncVop1(1u, 3u, 255u), 0x55AA1234u,
                    EncVop2(37u, 1u, 2u, 12u),   // v_add_nc_u32 v1, s12, v2
                    EncVop2(37u, 1u, 1u, 256u + 3u), // v_add_nc_u32 v1, v3, v1
                    EncMubuf0(28u, false, false), EncMubuf1(0u, 1u, 1u),
                    EncSopp(1u, 0)
                };
                const auto null_srv_dxbc = BuildFssmDxbc(
                    ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
                    {{5u, 1u, 0u, 12u}, {7u, 1u, 1u, 11u}},
                    {{0x300u, 0u, 0u, 16u, 0u, 8u, 4u}, {0x303u, 8u, 1u, 4u, 0u, 8u, 4u}},
                    {{3u, 0u, 1u, 0u, 8u}, {3u, 8u, 1u, 1u, 8u}}, null_srv_isa, 1u);
                D3D12_COMPUTE_PIPELINE_STATE_DESC null_cpso_desc{};
                null_cpso_desc.pRootSignature = srv_ind_rs.Get();
                null_cpso_desc.CS = {null_srv_dxbc.data(), null_srv_dxbc.size()};
                void* null_cpso = nullptr;
                if (null_srv_alias_ok) {
                    null_srv_alias_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
                            dev, 0x58)(dev, &null_cpso_desc, xsx::d3d::kIidID3D12PipelineState, &null_cpso)) &&
                        null_cpso;
                }

                D3D12_DESCRIPTOR_HEAP_DESC cpu_null_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u,
                                                       D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
                void* cpu_null_heap = nullptr;
                if (null_srv_alias_ok) {
                    null_srv_alias_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(
                            dev, 0x70)(dev, &cpu_null_hd, xsx::d3d::kIidID3D12DescriptorHeap, &cpu_null_heap)) &&
                        cpu_null_heap;
                }

                const UINT64 null_cs_table = reinterpret_cast<UINT64>(mapped) + SIZE_T(native_cap + 24u) * guest_descriptor_stride;
                if (null_srv_alias_ok) {
                    const UINT64 cpu_null_base = Vtbl<UINT64(WINAPI*)(void*)>(cpu_null_heap, 0x48)(cpu_null_heap);
                    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                        dev, ring_buf, nullptr, &ring_uav, null_cs_table + guest_descriptor_stride);

                    for (UINT num_elems : {0u, 76800u}) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC typed_null{};
                        typed_null.Format = DXGI_FORMAT_R32_UINT;
                        typed_null.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                        typed_null.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        typed_null.Buffer.NumElements = num_elems;
                        const UINT64 src_slot = cpu_null_base + (num_elems ? cbv_incr : 0u);
                        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(dev, 0x90)(
                            dev, nullptr, &typed_null, src_slot);
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
                            dev, 1u, null_cs_table, src_slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, null_cpso, 0u);
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, srv_ind_rs.Get());
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, null_cs_table);
                        D3D12_RESOURCE_BARRIER src_to_ind{};
                        src_to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_ind);
                        Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                            worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                        Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                            worker_cl, rb_buf, 0ULL, ring_buf, 1024ULL, sizeof(std::uint32_t));
                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                        void* one_list[1] = {worker_cl};
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, one_list);
                        if (!WaitQueueIdle(q, dev)) {
                            null_srv_alias_ok = false;
                            break;
                        }
                        std::uint32_t got_null_val = 0u;
                        if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                                rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                            got_null_val = rb_words[0];
                            rb_words[0] = 0xCAFE1111u;
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                        }
                        if (got_null_val != 0x55AA1234u) {
                            std::fprintf(stderr,
                                         "[FAIL] Canonical typed null SRV (NumElements=%u) on raw compute slot failed: got=0x%08x\n",
                                         num_elems, got_null_val);
                            null_srv_alias_ok = false;
                            break;
                        }
                    }

                    // Counter-probe: a NON-NULL typed R32_UINT SRV bound to expected_kind=11 MUST still fail PlanComputeAliases!
                    if (null_srv_alias_ok &&
                        GetEnvironmentVariableA("XSX_COMPUTE_BUFFER_ALIASES", alias_env, sizeof(alias_env)) > 0 &&
                        (!std::strcmp(alias_env, "auto") || !std::strcmp(alias_env, "snapshot")) &&
                        GetEnvironmentVariableA("XSX_STOP_BEFORE_TRACED_SUBMIT", stop_env, sizeof(stop_env)) > 0 &&
                        stop_env[0] == '1') {
                        D3D12_SHADER_RESOURCE_VIEW_DESC non_null_typed{};
                        non_null_typed.Format = DXGI_FORMAT_R32_UINT;
                        non_null_typed.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                        non_null_typed.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        non_null_typed.Buffer.NumElements = 16u;
                        const UINT64 bad_src = cpu_null_base + 2u * cbv_incr;
                        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(dev, 0x90)(
                            dev, sbuf, &non_null_typed, bad_src);
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
                            dev, 1u, null_cs_table, bad_src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, null_cpso, 0u);
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, srv_ind_rs.Get());
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, null_cs_table);
                        D3D12_RESOURCE_BARRIER src_to_ind{};
                        src_to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_ind);
                        Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                            worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                        Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                            worker_cl, rb_buf, 0ULL, ring_buf, 1024ULL, sizeof(std::uint32_t));
                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                        void* bad_one[1] = {worker_cl};
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, bad_one);
                        WaitQueueIdle(q, dev);

                        std::uint32_t after_non_null = 0u;
                        if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                                rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                            after_non_null = rb_words[0];
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                        }
                        if (after_non_null != 0xCAFE1111u) {
                            std::fprintf(stderr,
                                         "[FAIL] Non-null typed SRV kind mismatch was NOT rejected (got=0x%08x)\n",
                                         after_non_null);
                            null_srv_alias_ok = false;
                        }
                    }
                }
                if (cpu_null_heap) Vtbl<ULONG(WINAPI*)(void*)>(cpu_null_heap, 0x10)(cpu_null_heap);
                if (null_cpso) Vtbl<ULONG(WINAPI*)(void*)>(null_cpso, 0x10)(null_cpso);
                if (!null_srv_alias_ok) ring_alias_ok = false;
            }

            // RWTexture2D read-modify-write via portable table in ExecuteIndirect (reproducing step3l
            // CS_ResolveToGBufferTiled_7 / CS_ProjDecalResolve): image_get_resinfo + image_load + image_store
            // on a UAV Texture2D slot alongside an aliased buffer UAV must pass PlanComputeAliases, execute
            // accurately on GPU/WARP, and reject an SRV descriptor bound to the UAV texture slot.
            if (ring_alias_ok) {
                D3D12_DESCRIPTOR_RANGE1 rwtex_ranges[2]{
                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u},
                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 1u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1u},
                };
                D3D12_ROOT_PARAMETER1 rwtex_param{};
                rwtex_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                rwtex_param.DescriptorTable = {2u, rwtex_ranges};
                rwtex_param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                D3D12_VERSIONED_ROOT_SIGNATURE_DESC rwtex_vrs{};
                rwtex_vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
                rwtex_vrs.Desc_1_1 = {1u, &rwtex_param};
                Microsoft::WRL::ComPtr<ID3DBlob> rwtex_rsb;
                Microsoft::WRL::ComPtr<ID3D12RootSignature> rwtex_rs;
                bool rwtex_ok =
                    SUCCEEDED(D3D12SerializeVersionedRootSignature(&rwtex_vrs, &rwtex_rsb, nullptr)) &&
                    SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                        dev, 0u, rwtex_rsb->GetBufferPointer(), rwtex_rsb->GetBufferSize(), IID_PPV_ARGS(&rwtex_rs))) &&
                    rwtex_rs;

                const std::vector<std::uint32_t> rwtex_isa{
                    EncVop1(1u, 0u, 128u),
                    EncVop1(1u, 1u, 128u),
                    EncSmem0(3u, 16u, 8u), EncSmem1(125u, 0u),     // s_load_dwordx8 s[16:23], s[8:9], 0 (u0 RWTexture2D)
                    EncSmem0(2u, 0u, 8u), EncSmem1(125u, 32u),     // s_load_dwordx4 s[0:3], s[8:9], 32 (u1 RWByteAddressBuffer)
                    EncMimg0(14u, 0xFu, 1u), EncMimg1(0u, 2u, 4u, 0u), // image_get_resinfo v[2:5], v0, s[16:23] -> (4, 2)
                    EncMimg0(0u, 0xFu, 1u), EncMimg1(0u, 6u, 4u, 0u),  // image_load v[6:9], v[0:1], s[16:23] at (0,0)
                    EncVop1(1u, 8u, 256u + 2u),                        // v_mov_b32 v8, v2 (width = 4)
                    EncVop1(1u, 9u, 256u + 3u),                        // v_mov_b32 v9, v3 (height = 2)
                    EncVop1(1u, 0u, 129u),                             // v_mov_b32 v0, 1 -> store at (1,0)
                    EncMimg0(8u, 0xFu, 1u), EncMimg1(0u, 6u, 4u, 0u),  // image_store v[6:9], v[0:1], s[16:23]
                    EncMubuf0(28u, false, false, 0u), EncMubuf1(0u, 6u, 0u), // u1.Store(0, v6 = 0x41200000)
                    EncMubuf0(28u, false, false, 4u), EncMubuf1(0u, 2u, 0u), // u1.Store(4, v2 = 4)
                    EncSopp(1u, 0)
                };
                const auto rwtex_dxbc = BuildFssmDxbc(
                    ShaderStage::Compute, 11, (12u << 16) | 0x20u, {}, {},
                    {{6u, 1u, 0u, 2u}, {7u, 1u, 1u, 11u}},
                    {{0x303u, 0u, 0u, 4u, 0u, 8u, 8u}, {0x303u, 8u, 1u, 4u, 0u, 8u, 4u}},
                    {{3u, 0u, 1u, 0u, 0x0008u}, {3u, 8u, 1u, 1u, 0x0008u}}, rwtex_isa, 1u);
                D3D12_COMPUTE_PIPELINE_STATE_DESC rwtex_cpso_desc{};
                rwtex_cpso_desc.pRootSignature = rwtex_rs.Get();
                rwtex_cpso_desc.CS = {rwtex_dxbc.data(), rwtex_dxbc.size()};
                void* rwtex_cpso = nullptr;
                if (rwtex_ok) {
                    rwtex_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
                            dev, 0x58)(dev, &rwtex_cpso_desc, xsx::d3d::kIidID3D12PipelineState, &rwtex_cpso)) &&
                        rwtex_cpso;
                }

                D3D12_RESOURCE_DESC uav_tex_rd{};
                uav_tex_rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                uav_tex_rd.Width = 4u;
                uav_tex_rd.Height = 2u;
                uav_tex_rd.DepthOrArraySize = 1u;
                uav_tex_rd.MipLevels = 1u;
                uav_tex_rd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                uav_tex_rd.SampleDesc.Count = 1u;
                uav_tex_rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
                uav_tex_rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                void* uav_tex_res = nullptr;
                if (rwtex_ok) {
                    rwtex_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                        const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                            dev, &def_hp, D3D12_HEAP_FLAG_NONE, &uav_tex_rd, D3D12_RESOURCE_STATE_COMMON,
                            nullptr, xsx::d3d::kIidID3D12Resource, &uav_tex_res)) &&
                        uav_tex_res;
                }

                D3D12_PLACED_SUBRESOURCE_FOOTPRINT tex_fp{};
                UINT64 tex_total_bytes = 0ULL;
                diag->GetNativeDevice()->GetCopyableFootprints(&uav_tex_rd, 0u, 1u, 0ULL, &tex_fp, nullptr, nullptr, &tex_total_bytes);
                D3D12_RESOURCE_DESC tex_stage_rd = sb_rd;
                tex_stage_rd.Width = (std::max<UINT64>)(tex_total_bytes, 512ULL);
                void* tex_up = nullptr;
                void* tex_rb = nullptr;
                if (rwtex_ok) {
                    rwtex_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                        const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                            dev, &up_hp, D3D12_HEAP_FLAG_NONE, &tex_stage_rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                            nullptr, xsx::d3d::kIidID3D12Resource, &tex_up)) &&
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS,
                                                        const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES,
                                                        const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                            dev, &rb_hp, D3D12_HEAP_FLAG_NONE, &tex_stage_rd, D3D12_RESOURCE_STATE_COPY_DEST,
                            nullptr, xsx::d3d::kIidID3D12Resource, &tex_rb)) &&
                        tex_up && tex_rb;
                }

                D3D12_DESCRIPTOR_HEAP_DESC cpu_rwtex_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u,
                                                        D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
                void* cpu_rwtex_heap = nullptr;
                if (rwtex_ok) {
                    rwtex_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(
                            dev, 0x70)(dev, &cpu_rwtex_hd, xsx::d3d::kIidID3D12DescriptorHeap, &cpu_rwtex_heap)) &&
                        cpu_rwtex_heap;
                }

                if (rwtex_ok) {
                    std::uint8_t* up_bytes = nullptr;
                    if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(tex_up, 0x40)(
                            tex_up, 0u, nullptr, reinterpret_cast<void**>(&up_bytes))) && up_bytes) {
                        std::memset(up_bytes, 0, static_cast<std::size_t>(tex_stage_rd.Width));
                        const float p00[4] = {10.0f, 20.0f, 30.0f, 40.0f};
                        std::memcpy(up_bytes + tex_fp.Offset, p00, sizeof(p00));
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(tex_up, 0x48)(tex_up, 0u, nullptr);
                    }

                    Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
                    Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
                    D3D12_RESOURCE_BARRIER to_cd{};
                    to_cd.Transition = {static_cast<ID3D12Resource*>(uav_tex_res), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                        D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cl, 0xD0)(cl, 1u, &to_cd);
                    D3D12_TEXTURE_COPY_LOCATION dst_loc{}, src_loc{};
                    dst_loc.pResource = static_cast<ID3D12Resource*>(uav_tex_res);
                    dst_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dst_loc.SubresourceIndex = 0u;
                    src_loc.pResource = static_cast<ID3D12Resource*>(tex_up);
                    src_loc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src_loc.PlacedFootprint = tex_fp;
                    Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                       const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
                        cl, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
                    D3D12_RESOURCE_BARRIER to_uav{};
                    to_uav.Transition = {static_cast<ID3D12Resource*>(uav_tex_res), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                         D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cl, 0xD0)(cl, 1u, &to_uav);
                    Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
                    void* init_lists[1] = {cl};
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, init_lists);
                    WaitQueueIdle(q, dev);

                    const UINT64 rwtex_table = reinterpret_cast<UINT64>(mapped) + SIZE_T(native_cap + 28u) * guest_descriptor_stride;
                    const UINT64 cpu_rwtex_base = Vtbl<UINT64(WINAPI*)(void*)>(cpu_rwtex_heap, 0x48)(cpu_rwtex_heap);
                    D3D12_UNORDERED_ACCESS_VIEW_DESC tex_uav_desc{};
                    tex_uav_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                    tex_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                        dev, uav_tex_res, nullptr, &tex_uav_desc, cpu_rwtex_base);
                    Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
                        dev, 1u, rwtex_table, cpu_rwtex_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                        dev, ring_buf, nullptr, &ring_uav, rwtex_table + guest_descriptor_stride);

                    Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                    Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, rwtex_cpso, 0u);
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                    Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, rwtex_rs.Get());
                    Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, rwtex_table);
                    D3D12_RESOURCE_BARRIER src_to_ind{};
                    src_to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                             D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_ind);
                    Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                        worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                    Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                        worker_cl, rb_buf, 0ULL, ring_buf, 1024ULL, 8ULL);
                    D3D12_RESOURCE_BARRIER uav_to_cs{};
                    uav_to_cs.Transition = {static_cast<ID3D12Resource*>(uav_tex_res), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_cs);
                    D3D12_TEXTURE_COPY_LOCATION rb_dst{}, rb_src{};
                    rb_dst.pResource = static_cast<ID3D12Resource*>(tex_rb);
                    rb_dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    rb_dst.PlacedFootprint = tex_fp;
                    rb_src.pResource = static_cast<ID3D12Resource*>(uav_tex_res);
                    rb_src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    rb_src.SubresourceIndex = 0u;
                    Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                                       const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(worker_cl, 0x80)(
                        worker_cl, &rb_dst, 0u, 0u, 0u, &rb_src, nullptr);
                    Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                    void* exec_one[1] = {worker_cl};
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, exec_one);
                    rwtex_ok = WaitQueueIdle(q, dev);

                    std::uint32_t out_w0 = 0u, out_w1 = 0u;
                    if (rwtex_ok && SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                            rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                        out_w0 = rb_words[0];
                        out_w1 = rb_words[1];
                        rb_words[0] = 0xCAFE2222u;
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                    }
                    std::uint32_t tex_p10[4]{};
                    std::uint8_t* rb_tex_bytes = nullptr;
                    if (rwtex_ok && SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(tex_rb, 0x40)(
                            tex_rb, 0u, nullptr, reinterpret_cast<void**>(&rb_tex_bytes))) && rb_tex_bytes) {
                        std::memcpy(tex_p10, rb_tex_bytes + tex_fp.Offset + 16u, sizeof(tex_p10));
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(tex_rb, 0x48)(tex_rb, 0u, nullptr);
                    }
                    if (!rwtex_ok || out_w0 != BitsF32(10.0f) || out_w1 != 4u ||
                        tex_p10[0] != BitsF32(10.0f) || tex_p10[1] != BitsF32(20.0f) ||
                        tex_p10[2] != 4u || tex_p10[3] != 2u) {
                        std::fprintf(stderr,
                                     "[FAIL] Indirect RWTexture2D read-modify-write failed: buf=(0x%08x,%u) tex10=(0x%08x,0x%08x,%u,%u)\n",
                                     out_w0, out_w1, tex_p10[0], tex_p10[1], tex_p10[2], tex_p10[3]);
                        rwtex_ok = false;
                    }

                    // Counter-probe: binding an SRV Texture2D (writable=false) into u0 (expected_writable=true)
                    // MUST be rejected by PlanComputeAliases before submission when XSX_STOP_BEFORE_TRACED_SUBMIT=1.
                    if (rwtex_ok &&
                        GetEnvironmentVariableA("XSX_COMPUTE_BUFFER_ALIASES", alias_env, sizeof(alias_env)) > 0 &&
                        (!std::strcmp(alias_env, "auto") || !std::strcmp(alias_env, "snapshot")) &&
                        GetEnvironmentVariableA("XSX_STOP_BEFORE_TRACED_SUBMIT", stop_env, sizeof(stop_env)) > 0 &&
                        stop_env[0] == '1') {
                        D3D12_SHADER_RESOURCE_VIEW_DESC tex_srv_desc{};
                        tex_srv_desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                        tex_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                        tex_srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        tex_srv_desc.Texture2D.MipLevels = 1u;
                        const UINT64 bad_tex_src = cpu_rwtex_base + cbv_incr;
                        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(dev, 0x90)(
                            dev, uav_tex_res, &tex_srv_desc, bad_tex_src);
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
                            dev, 1u, rwtex_table, bad_tex_src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, rwtex_cpso, 0u);
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, rwtex_rs.Get());
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, rwtex_table);
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_ind);
                        Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                            worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                        Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                            worker_cl, rb_buf, 0ULL, ring_buf, 1024ULL, sizeof(std::uint32_t));
                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, exec_one);
                        WaitQueueIdle(q, dev);

                        std::uint32_t after_bad_tex = 0u;
                        if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                                rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                            after_bad_tex = rb_words[0];
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                        }
                        if (after_bad_tex != 0xCAFE2222u) {
                            std::fprintf(stderr,
                                         "[FAIL] SRV bound to RWTexture2D slot was NOT rejected by PlanComputeAliases (got=0x%08x)\n",
                                         after_bad_tex);
                            rwtex_ok = false;
                        }
                    }
                }
                if (cpu_rwtex_heap) Vtbl<ULONG(WINAPI*)(void*)>(cpu_rwtex_heap, 0x10)(cpu_rwtex_heap);
                if (tex_rb) Vtbl<ULONG(WINAPI*)(void*)>(tex_rb, 0x10)(tex_rb);
                if (tex_up) Vtbl<ULONG(WINAPI*)(void*)>(tex_up, 0x10)(tex_up);
                if (uav_tex_res) Vtbl<ULONG(WINAPI*)(void*)>(uav_tex_res, 0x10)(uav_tex_res);
                if (rwtex_cpso) Vtbl<ULONG(WINAPI*)(void*)>(rwtex_cpso, 0x10)(rwtex_cpso);
                if (!rwtex_ok) ring_alias_ok = false;
            }

            // Read-only RWByteAddressBuffer UAV sub-range overlapping a whole-arena ByteAddressBuffer SRV
            // on the same placed buffer (reproducing step3m CS_ResolveToGBufferTiled_7 t0s22 [0..174MiB) SRV +
            // t0s34 sub-range UAV executing only rawBufferLoad): must pass PlanComputeAliases without false
            // rec_inv=1 overlap invalidation, execute cleanly on GPU/WARP, and still reject genuine UAV writes
            // overlapping the SRV range!
            if (ring_alias_ok) {
                D3D12_DESCRIPTOR_RANGE1 ro_uav_ranges[3]{
                    {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u},
                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 1u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 1u},
                    {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 2u, 1u, D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 2u},
                };
                D3D12_ROOT_PARAMETER1 ro_uav_param{};
                ro_uav_param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                ro_uav_param.DescriptorTable = {3u, ro_uav_ranges};
                ro_uav_param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
                D3D12_VERSIONED_ROOT_SIGNATURE_DESC ro_uav_vrs{};
                ro_uav_vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
                ro_uav_vrs.Desc_1_1 = {1u, &ro_uav_param};
                Microsoft::WRL::ComPtr<ID3DBlob> ro_uav_rsb;
                Microsoft::WRL::ComPtr<ID3D12RootSignature> ro_uav_rs;
                bool ro_uav_ok =
                    SUCCEEDED(D3D12SerializeVersionedRootSignature(&ro_uav_vrs, &ro_uav_rsb, nullptr)) &&
                    SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
                        dev, 0u, ro_uav_rsb->GetBufferPointer(), ro_uav_rsb->GetBufferSize(), IID_PPV_ARGS(&ro_uav_rs))) &&
                    ro_uav_rs;

                // Shader 1: u1 (s[4:7]) is RWByteAddressBuffer overlapping t0 (s[0:3]), but ONLY executes buffer_load_dword;
                // output goes to non-overlapping u2 (s[16:19]).
                const std::vector<std::uint32_t> ro_uav_isa{
                    EncSmem0(2u, 0u, 8u), EncSmem1(125u, 0u),       // s[0:3]   = t0 ([0..2048) SRV)
                    EncSmem0(2u, 4u, 8u), EncSmem1(125u, 32u),      // s[4:7]   = u1 ([768..832) read-only UAV)
                    EncSmem0(2u, 16u, 8u), EncSmem1(125u, 64u),     // s[16:19] = u2 ([4096..4160) output UAV)
                    EncVop1(1u, 0u, 128u),                          // v0 = 0
                    EncMubuf0(12u, true, false, 256u), EncMubuf1(0u, 1u, 0u), // v1 = t0.Load(256)
                    EncMubuf0(12u, true, false, 0u), EncMubuf1(0u, 2u, 1u),   // v2 = u1.Load(0)
                    EncVop2(37u, 3u, 1u, 256u + 2u),                // v3 = v1 + v2
                    EncMubuf0(28u, true, false, 0u), EncMubuf1(0u, 3u, 4u),   // u2.Store(0, v3)
                    EncSopp(1u, 0)
                };
                const auto ro_uav_dxbc = BuildFssmDxbc(
                    ShaderStage::Compute, 11, (20u << 16) | 0x20u, {}, {},
                    {{5u, 1u, 0u, 12u}, {7u, 1u, 1u, 11u}, {7u, 1u, 2u, 11u}},
                    {{0x300u, 0u, 0u, 4u, 0u, 8u, 4u},
                     {0x303u, 8u, 1u, 4u, 0u, 8u, 4u},
                     {0x303u, 16u, 2u, 4u, 0u, 8u, 4u}},
                    {{3u, 0u, 1u, 0u, 8u}, {3u, 8u, 1u, 1u, 8u}, {3u, 16u, 1u, 2u, 8u}}, ro_uav_isa, 1u);

                // Shader 2 (Counter-probe): u1 ALSO executes buffer_store_dword, genuinely mutating bytes overlapping t0!
                const std::vector<std::uint32_t> mut_uav_isa{
                    EncSmem0(2u, 0u, 8u), EncSmem1(125u, 0u),
                    EncSmem0(2u, 4u, 8u), EncSmem1(125u, 32u),
                    EncSmem0(2u, 16u, 8u), EncSmem1(125u, 64u),
                    EncVop1(1u, 0u, 128u),
                    EncMubuf0(12u, true, false, 256u), EncMubuf1(0u, 1u, 0u),
                    EncMubuf0(28u, true, false, 0u), EncMubuf1(0u, 1u, 1u),   // u1.Store(0, v1) -> mutates=true!
                    EncMubuf0(28u, true, false, 0u), EncMubuf1(0u, 1u, 4u),
                    EncSopp(1u, 0)
                };
                const auto mut_uav_dxbc = BuildFssmDxbc(
                    ShaderStage::Compute, 11, (20u << 16) | 0x20u, {}, {},
                    {{5u, 1u, 0u, 12u}, {7u, 1u, 1u, 11u}, {7u, 1u, 2u, 11u}},
                    {{0x300u, 0u, 0u, 4u, 0u, 8u, 4u},
                     {0x303u, 8u, 1u, 4u, 0u, 8u, 4u},
                     {0x303u, 16u, 2u, 4u, 0u, 8u, 4u}},
                    {{3u, 0u, 1u, 0u, 8u}, {3u, 8u, 1u, 1u, 8u}, {3u, 16u, 1u, 2u, 8u}}, mut_uav_isa, 1u);

                D3D12_COMPUTE_PIPELINE_STATE_DESC ro_uav_cpso_desc{};
                ro_uav_cpso_desc.pRootSignature = ro_uav_rs.Get();
                ro_uav_cpso_desc.CS = {ro_uav_dxbc.data(), ro_uav_dxbc.size()};
                void* ro_uav_cpso = nullptr;
                D3D12_COMPUTE_PIPELINE_STATE_DESC mut_uav_cpso_desc{};
                mut_uav_cpso_desc.pRootSignature = ro_uav_rs.Get();
                mut_uav_cpso_desc.CS = {mut_uav_dxbc.data(), mut_uav_dxbc.size()};
                void* mut_uav_cpso = nullptr;
                if (ro_uav_ok) {
                    ro_uav_ok =
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
                            dev, 0x58)(dev, &ro_uav_cpso_desc, xsx::d3d::kIidID3D12PipelineState, &ro_uav_cpso)) &&
                        SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
                            dev, 0x58)(dev, &mut_uav_cpso_desc, xsx::d3d::kIidID3D12PipelineState, &mut_uav_cpso)) &&
                        ro_uav_cpso && mut_uav_cpso;
                }

                if (ro_uav_ok) {
                    std::uint8_t* seed_ptr = nullptr;
                    if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(ind_up, 0x40)(
                            ind_up, 0u, nullptr, reinterpret_cast<void**>(&seed_ptr))) && seed_ptr) {
                        std::memset(seed_ptr, 0, 1024u);
                        const std::uint32_t w256 = 0x12340000u;
                        const std::uint32_t w768 = 0x00005678u;
                        const D3D12_DISPATCH_ARGUMENTS dargs_ro{1u, 1u, 1u};
                        std::memcpy(seed_ptr + 256u, &w256, sizeof(w256));
                        std::memcpy(seed_ptr + 512u, &dargs_ro, sizeof(dargs_ro));
                        std::memcpy(seed_ptr + 768u, &w768, sizeof(w768));
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(ind_up, 0x48)(ind_up, 0u, nullptr);
                    }
                    Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
                    Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
                    D3D12_RESOURCE_BARRIER cs_to_cd{};
                    cs_to_cd.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                           D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cl, 0xD0)(cl, 1u, &cs_to_cd);
                    Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(
                        cl, ring_buf, 0ULL, ind_up, 0ULL, 1024ULL);
                    D3D12_RESOURCE_BARRIER cd_to_ind{};
                    cd_to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                            D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cl, 0xD0)(cl, 1u, &cd_to_ind);
                    Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
                    void* seed_ro[1] = {cl};
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, seed_ro);
                    WaitQueueIdle(q, dev);

                    const UINT64 ro_table = reinterpret_cast<UINT64>(mapped) + SIZE_T(native_cap + 32u) * guest_descriptor_stride;
                    D3D12_SHADER_RESOURCE_VIEW_DESC arena_srv{};
                    arena_srv.Format = DXGI_FORMAT_R32_TYPELESS;
                    arena_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    arena_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    arena_srv.Buffer.FirstElement = 0u;
                    arena_srv.Buffer.NumElements = 512u; // [0..2048)
                    arena_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(dev, 0x90)(
                        dev, ring_buf, &arena_srv, ro_table);

                    D3D12_UNORDERED_ACCESS_VIEW_DESC overlap_ro_uav{};
                    overlap_ro_uav.Format = DXGI_FORMAT_R32_TYPELESS;
                    overlap_ro_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    overlap_ro_uav.Buffer.FirstElement = 768u / 4u; // [768..832), inside [0..2048)!
                    overlap_ro_uav.Buffer.NumElements = 16u;
                    overlap_ro_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                        dev, ring_buf, nullptr, &overlap_ro_uav, ro_table + guest_descriptor_stride);

                    D3D12_UNORDERED_ACCESS_VIEW_DESC out_uav{};
                    out_uav.Format = DXGI_FORMAT_R32_TYPELESS;
                    out_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    out_uav.Buffer.FirstElement = 4096u / 4u; // [4096..4160), disjoint from [0..2048)
                    out_uav.Buffer.NumElements = 16u;
                    out_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                        dev, ring_buf, nullptr, &out_uav, ro_table + 2u * guest_descriptor_stride);

                    Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                    Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, ro_uav_cpso, 0u);
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                    Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, ro_uav_rs.Get());
                    Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, ro_table);
                    Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                        worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                    Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                    Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                        worker_cl, rb_buf, 0ULL, ring_buf, 4096ULL, sizeof(std::uint32_t));
                    Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                    void* exec_ro[1] = {worker_cl};
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, exec_ro);
                    ro_uav_ok = WaitQueueIdle(q, dev);

                    std::uint32_t got_ro_sum = 0u;
                    if (ro_uav_ok && SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                            rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                        got_ro_sum = rb_words[0];
                        rb_words[0] = 0xCAFE3333u;
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                    }
                    if (!ro_uav_ok || got_ro_sum != 0x12345678u) {
                        std::fprintf(stderr,
                                     "[FAIL] Read-only RWByteAddressBuffer overlapping whole-arena SRV failed: ok=%d got=0x%08x\n",
                                     ro_uav_ok ? 1 : 0, got_ro_sum);
                        ro_uav_ok = false;
                    }

                    // Counter-probe: mut_uav_cpso writes to u1 ([768..832)), overlapping t0 ([0..2048))!
                    // PlanComputeAliases MUST set invalid=true and abort submission under XSX_STOP_BEFORE_TRACED_SUBMIT=1.
                    if (ro_uav_ok &&
                        GetEnvironmentVariableA("XSX_COMPUTE_BUFFER_ALIASES", alias_env, sizeof(alias_env)) > 0 &&
                        (!std::strcmp(alias_env, "auto") || !std::strcmp(alias_env, "snapshot")) &&
                        GetEnvironmentVariableA("XSX_STOP_BEFORE_TRACED_SUBMIT", stop_env, sizeof(stop_env)) > 0 &&
                        stop_env[0] == '1') {
                        D3D12_RESOURCE_BARRIER src_to_ind{};
                        src_to_ind.Transition = {static_cast<ID3D12Resource*>(ring_buf), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT};
                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, mut_uav_cpso, 0u);
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, ro_uav_rs.Get());
                        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, ro_table);
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_ind);
                        Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(worker_cl, 0x1E8)(
                            worker_cl, disp_sig.Get(), 1u, ring_buf, 512ULL, nullptr, 0ULL);
                        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                        Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                            worker_cl, rb_buf, 0ULL, ring_buf, 4096ULL, sizeof(std::uint32_t));
                        Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);

                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, exec_ro);
                        WaitQueueIdle(q, dev);

                        std::uint32_t after_mut_overlap = 0u;
                        if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                                rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words) {
                            after_mut_overlap = rb_words[0];
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                        }
                        if (after_mut_overlap != 0xCAFE3333u) {
                            std::fprintf(stderr,
                                         "[FAIL] Mutating RWByteAddressBuffer overlapping SRV was NOT rejected by PlanComputeAliases (got=0x%08x)\n",
                                         after_mut_overlap);
                            ro_uav_ok = false;
                        }

                        // The same direct kernel reads exactly [256,260). Move the writable
                        // view across that word, then away from it, keeping the full-arena SRV.
                        for (const UINT first : {256u, 768u}) {
                            if (!ro_uav_ok) break;
                            overlap_ro_uav.Buffer.FirstElement = first / 4;
                            Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(dev, 0x98)(
                                dev, ring_buf, nullptr, &overlap_ro_uav, ro_table + guest_descriptor_stride);
                            auto src_to_uav = uav_to_src;
                            std::swap(src_to_uav.Transition.StateBefore, src_to_uav.Transition.StateAfter);
                            Vtbl<HRESULT(WINAPI*)(void*)>(worker_alloc, 0x40)(worker_alloc);
                            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(worker_cl, 0x458)(worker_cl, worker_alloc, mut_uav_cpso, 0u);
                            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(worker_cl, 0x100)(worker_cl, 1u, wh);
                            Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(worker_cl, 0x108)(worker_cl, ro_uav_rs.Get());
                            Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(worker_cl, 0x118)(worker_cl, 0u, ro_table);
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &src_to_uav);
                            Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(worker_cl, 0x70)(worker_cl, 1u, 1u, 1u);
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(worker_cl, 0xD0)(worker_cl, 1u, &uav_to_src);
                            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(worker_cl, 0x78)(
                                worker_cl, rb_buf, 0ULL, ring_buf, 4096ULL, sizeof(std::uint32_t));
                            Vtbl<HRESULT(WINAPI*)(void*)>(worker_cl, 0x48)(worker_cl);
                            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, exec_ro);
                            const UINT expected_word = first == 256u ? 0xCAFE3333u : 0x12340000u;
                            UINT actual_word{};
                            ro_uav_ok = WaitQueueIdle(q, dev) &&
                                SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                                    rb_buf, 0u, nullptr, reinterpret_cast<void**>(&rb_words))) && rb_words;
                            if (ro_uav_ok) {
                                actual_word = *rb_words;
                                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
                                ro_uav_ok = actual_word == expected_word;
                            }
                            std::fprintf(stderr, "[%s] Finite RAW direct read [256,260), UAV first=%u got=%08x expected=%08x\n",
                                         ro_uav_ok ? "PASS" : "FAIL", first, actual_word, expected_word);
                        }
                    }
                }
                if (mut_uav_cpso) Vtbl<ULONG(WINAPI*)(void*)>(mut_uav_cpso, 0x10)(mut_uav_cpso);
                if (ro_uav_cpso) Vtbl<ULONG(WINAPI*)(void*)>(ro_uav_cpso, 0x10)(ro_uav_cpso);
                if (!ro_uav_ok) ring_alias_ok = false;
            }
        }

        if (worker_cl_2) Vtbl<ULONG(WINAPI*)(void*)>(worker_cl_2, 0x10)(worker_cl_2);
        if (worker_alloc_2) Vtbl<ULONG(WINAPI*)(void*)>(worker_alloc_2, 0x10)(worker_alloc_2);
        if (worker_cl) Vtbl<ULONG(WINAPI*)(void*)>(worker_cl, 0x10)(worker_cl);
        if (worker_alloc) Vtbl<ULONG(WINAPI*)(void*)>(worker_alloc, 0x10)(worker_alloc);
        if (ind_cpso) Vtbl<ULONG(WINAPI*)(void*)>(ind_cpso, 0x10)(ind_cpso);
        if (ind_up) Vtbl<ULONG(WINAPI*)(void*)>(ind_up, 0x10)(ind_up);
        if (ring_buf) Vtbl<ULONG(WINAPI*)(void*)>(ring_buf, 0x10)(ring_buf);

        if (!ring_alias_ok || got_ring_word != kSubmittedRingWord) {
            std::fprintf(stderr,
                         "[FAIL] Folded >1M indirect compute / in-ring constant staging failed: ok=%d got=0x%08x expected=0x%08x\n",
                         ring_alias_ok ? 1 : 0, got_ring_word, kSubmittedRingWord);
            Vtbl<ULONG(WINAPI*)(void*)>(folded_heap, 0x10)(folded_heap);
            UnmapViewOfFile(mapped);
            return false;
        }
    }
    Vtbl<ULONG(WINAPI*)(void*)>(folded_heap, 0x10)(folded_heap);
    UnmapViewOfFile(mapped);
    xsx::d3d::XsxPlacedHeapWatchTelemetry folded_stats{};
    diag->GetPlacedHeapWatchTelemetry(&folded_stats);
    if (!folded_ok || folded_blue != px2 || folded_green != px1) {
        std::fprintf(stderr, "[FAIL] Late folded table update: blue=%08x green=%08x\n", folded_blue, folded_green);
        return false;
    }
    std::printf("[PASS] Late resource/sampler writes through a heap switch (dirty=%llu, materialized=%llu); "
                "mapped tail above one million slots tracked in both directions (full scans=%llu, materialized=%llu)\n",
                ww_late.dirty_pages_observed, ww_late.descriptors_materialized,
                folded_stats.fallback_scans, folded_stats.descriptors_materialized);

    // 7. Compute-Shader-Gegenprobe: USER_SGPR_COUNT=7 (gid.x in s7!) + META kind=5 (s6 = ResourceDescriptorHeap-Basis!)
    //    Dispatch(3, 1, 1) liest Dword 0 (=42) aus Slot 68002 via s_load_dwordx4 s[0:3], s[6:7], s0 (>>5u!)
    //    und schreibt gid.x * 100 + 42 nach RWByteAddressBuffer u0 (RootUAV Param 0).
    D3D12_ROOT_PARAMETER1 cs_rp[2]{};
    cs_rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    cs_rp[0].Descriptor.ShaderRegister = 0u;
    cs_rp[0].Descriptor.RegisterSpace = 0u;
    cs_rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    cs_rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    cs_rp[1].Constants.ShaderRegister = 503u;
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

    // Replacing a valid raw SRV with an unmapped V# must also replace the
    // native descriptor. The preceding draw read 191 from this same slot.
    std::uint32_t unmapped[4]{};
    EncodeGfx10VSharp(0x00007ffffff00000ULL, 1u, 64u, DXGI_FORMAT_UNKNOWN, false, unmapped);
    std::memcpy(cbv_mem + (kTableBaseSlot + 2u) * cbv_incr, unmapped, sizeof(unmapped));
    std::uint32_t replaced_pixel = 0xffffffffu;
    const bool null_srv_ok = run_draw_and_read(3u, 5u, replaced_pixel) && replaced_pixel == (px2 & 0x00ffffffu);
    if (!null_srv_ok) {
        std::fprintf(stderr, "[FAIL] Unmapped raw SRV retained data in alpha channel: %u\n", replaced_pixel >> 24);
    }

    // The same compiled shader must accept a new numeric view of the same
    // source buffer. Signed and unsigned atomics can share a destination.
    const std::vector<std::uint32_t> typed_isa{
        EncSmem0(2, 0, 8), EncSmem1(124, 0),
        EncSmem0(2, 4, 8), EncSmem1(124, 32),
        EncMubuf0(1, false, false), EncMubuf1(0, 2, 0),       // load two formatted channels
        EncMubuf0(28, false, false, 0), EncMubuf1(0, 2, 1),
        EncMubuf0(28, false, false, 4), EncMubuf1(0, 3, 1),
        EncVop1(1, 4, 133),                                   // initial value 5
        EncMubuf0(28, false, false, 8), EncMubuf1(0, 4, 1),
        EncVop1(1, 5, 255), 0x80000001u,
        EncMubuf0(53, false, false, 8) | (1u << 14), EncMubuf1(0, 5, 1),
        EncMubuf0(28, false, false, 12), EncMubuf1(0, 5, 1),
        EncVop1(1, 6, 137),                                   // unsigned minimum with 9
        EncMubuf0(54, false, false, 8) | (1u << 14), EncMubuf1(0, 6, 1),
        EncMubuf0(28, false, false, 16), EncMubuf1(0, 6, 1),
        EncVop1(1, 7, 144),
        EncMubuf0(58, false, false, 8), EncMubuf1(0, 7, 1),
        EncMubuf0(58, false, false, 8), EncMubuf1(0, 7, 1),
        EncMubuf0(0, false, false, 8), EncMubuf1(0, 11, 1),   // read the existing UAV binding
        EncMubuf0(28, false, false, 20), EncMubuf1(0, 11, 1),
        EncSopp(1, 0)
    };
    const auto typed_shader = BuildFssmDxbc(ShaderStage::Compute, 11, (10u << 16) | 0x20u, {}, {},
        {{3, 1, 0, 10}, {6, 1, 1, 10}}, {{0x300, 0, 0, 4, 0, 8, 4}, {0x303, 8, 1, 4, 0, 8, 4}},
        {{3, 0, 1, 0, 0x0008}, {3, 8, 1, 1, 0x0008}}, typed_isa, 1u);
    D3D12_COMPUTE_PIPELINE_STATE_DESC typed_pso_desc{};
    typed_pso_desc.pRootSignature = game_rs;
    typed_pso_desc.CS = {typed_shader.data(), typed_shader.size()};
    void* typed_pso = nullptr;
    const auto typed_hr = Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**)>(
        dev, 0x58)(dev, &typed_pso_desc, xsx::d3d::kIidID3D12PipelineState, &typed_pso);
    const auto typed_table = reinterpret_cast<UINT64>(cbv_mem) + UINT64(kTableBaseSlot + 8u) * cbv_incr;
    bool typed_ok = SUCCEEDED(typed_hr) && typed_pso;
    PlacedHeapDescExt staging_desc{};
    staging_desc.base = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    Microsoft::WRL::ComPtr<IUnknown> staging_heap;
    const auto staging_hr = Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &staging_desc.base, xsx::d3d::kIidID3D12DescriptorHeap, reinterpret_cast<void**>(staging_heap.GetAddressOf()));
    typed_ok = typed_ok && SUCCEEDED(staging_hr) && staging_heap;
    const auto staging_slot = typed_ok ? Vtbl<UINT64(WINAPI*)(void*)>(staging_heap.Get(), 0x48)(staging_heap.Get()) : 0;
    for (auto format : {DXGI_FORMAT_R16G16_UINT, DXGI_FORMAT_R16G16_SINT, DXGI_FORMAT_R16G16_UNORM}) {
        if (!typed_ok) break;
        D3D12_SHADER_RESOURCE_VIEW_DESC input{};
        input.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        input.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        input.Format = format;
        input.Buffer.FirstElement = 15;
        input.Buffer.NumElements = 1;
        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, UINT64)>(
            dev, 0x90)(dev, sbuf, &input, staging_slot);
        Vtbl<void(WINAPI*)(void*, UINT, UINT64, UINT64, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xc0)(
            dev, 1, typed_table, staging_slot, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_UNORDERED_ACCESS_VIEW_DESC output{};
        output.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        output.Buffer.NumElements = 8;
        output.Format = format == DXGI_FORMAT_R16G16_SINT ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R32_UINT;
        Vtbl<void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, UINT64)>(
            dev, 0x98)(dev, out_uav, nullptr, &output, typed_table + cbv_incr);
        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, typed_pso, 0u);
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 1u, cs_heaps);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, game_rs);
        Vtbl<void(WINAPI*)(void*, UINT, UINT64)>(cl, 0x118)(cl, 0u, typed_table);
        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(cl, 0x70)(cl, 1u, 1u, 1u);
        Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(cl, rb_buf, 0, out_uav, 0, 24);
        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cs_lists);
        if (!WaitQueueIdle(q, dev)) { typed_ok = false; break; }
        std::uint32_t* words = nullptr;
        Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
            rb_buf, 0u, nullptr, reinterpret_cast<void**>(&words));
        if (!words) { typed_ok = false; break; }
        bool values = words[0] == (format == DXGI_FORMAT_R16G16_SINT ? 0xffff8000u : 32768u) && words[1] == 32767u;
        if (format == DXGI_FORMAT_R16G16_UNORM)
            values = std::abs(std::bit_cast<float>(words[0]) - 32768.f / 65535.f) < 2e-7f &&
                     std::abs(std::bit_cast<float>(words[1]) - 32767.f / 65535.f) < 2e-7f;
        typed_ok = values && words[2] == 25 && words[3] == 5 && words[4] == 0x80000001u && words[5] == 25;
        if (!typed_ok) std::fprintf(stderr, "[FAIL] Typed GPU buffer format %u read %08x %08x %08x %08x %08x %08x\n",
            unsigned(format), words[0], words[1], words[2], words[3], words[4], words[5]);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
    }
    if (typed_pso) Vtbl<ULONG(WINAPI*)(void*)>(typed_pso, 0x10)(typed_pso);
    if (typed_ok) std::puts("[PASS] GPU buffer format conversion, typed atomics and descriptor replacement");

    const bool placed_ok = TestPlacedBufferAddresses({
        dev, q, cl, alloc, cbv_heap, game_rs, sbuf, out_uav, rb_buf, typed_table, cbv_incr});
    const bool command_memory_ok = TestCommandMemoryRootSrv({
        dev, q, cl, alloc, cbv_heap, game_rs, sbuf, out_uav, rb_buf, typed_table, cbv_incr});
    const bool mrt_ok = TestMrtArraySlices(dev, diag, q, alloc, cl);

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

    if (!cs_ok || !null_srv_ok || !typed_ok || !placed_ok || !command_memory_ok || !mrt_ok) return false;

    std::printf("[PASS] PKT-19 GPU Descriptor-Index & WriteWatch Oracle verified (tableBase=%u > 65535, "
                "samp3_R=%d vs samp0_R=%d, dyn_G=%d->B=%d, struct_A=%d, CS=(42,106,170), idle_dirty=0, upd_dirty=1)\n",
                kTableBaseSlot, r1, r_pt, g1, b2, a1);
    return true;
}

} // namespace xsx::shader
