#include "d3d12_xs_pkt21_tests.h"

#include "common/telemetry.h"
#include "shader/dxbc_container.h"
#include "shader/scarlett_root_abi.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shims/d3d12_xs/gfx10_surface_layout.h"

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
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
BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t flags, std::uintptr_t* num_pages_inout,
                                      std::uintptr_t* page_array_out);
BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array);
void* WINAPI XMemMapPhysicalPages(void* virtual_address, std::uintptr_t num_pages,
                                  const std::uintptr_t* page_array);
BOOL WINAPI XMemMapPhysicalPagesScatter(void* const* virtual_addresses, std::uintptr_t num_pages,
                                        const std::uintptr_t* page_array);
BOOL WINAPI XMemWritePhysicalPages(const std::uintptr_t* page_array, std::uint16_t page_offset,
                                   const void* src_data, std::size_t byte_count);
}

namespace xsx::shader {

namespace {

template <typename T>
T Vtbl(void* obj, std::size_t byte_off) noexcept {
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vt[byte_off / sizeof(void*)]);
}

inline std::uint32_t BitsF32(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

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
        if (blk > 0u) {
            out.insert(out.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                       raw.begin() + static_cast<std::ptrdiff_t>(pos + blk));
        }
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
        PushU32(c, static_cast<std::uint32_t>(e.mask) | (static_cast<std::uint32_t>(e.rw_mask) << 8));
        PushU32(c, 0u);
    }
    while ((strs.size() & 3u) != 0u) strs.push_back(0u);
    c.insert(c.end(), strs.begin(), strs.end());
    return c;
}

std::vector<std::uint8_t> BuildFssmDxbc(ShaderStage stage,
                                        std::int32_t active_slot,
                                        std::uint32_t stage_flags,
                                        const std::vector<SignatureElement>& ins,
                                        const std::vector<SignatureElement>& outs,
                                        const std::vector<PsvBindSpec>& psv_binds,
                                        const std::vector<RawRsrc>& rsrcs,
                                        const std::vector<RawMeta>& metas,
                                        const std::vector<std::uint32_t>& isa_words) {
    std::vector<std::uint8_t> psv;
    PushU32(psv, 0x34u);
    const std::size_t h0 = psv.size();
    psv.resize(h0 + 0x34u, 0u);
    psv[h0 + 24u] = static_cast<std::uint8_t>(stage);
    psv[h0 + 0x1Cu] = static_cast<std::uint8_t>(ins.size());
    psv[h0 + 0x1Du] = static_cast<std::uint8_t>(outs.size());
    PushU32(psv, static_cast<std::uint32_t>(psv_binds.size()));
    if (!psv_binds.empty()) {
        PushU32(psv, 24u);
        for (const auto& b : psv_binds) {
            PushU32(psv, b.res_type);
            PushU32(psv, b.space);
            PushU32(psv, b.reg);
            PushU32(psv, b.reg);
            PushU32(psv, b.res_kind);
            PushU32(psv, 0u);
        }
    }
    PushU32(psv, 4u); PushU32(psv, 0u);
    PushU32(psv, 1u); PushU32(psv, 0u);
    if (!ins.empty() || !outs.empty()) {
        PushU32(psv, 16u);
        for (const auto& in_el : ins) {
            std::uint8_t se[16]{};
            se[8] = 1u;
            se[11] = (in_el.system_value == 1u) ? 3u : 0u;
            se[12] = static_cast<std::uint8_t>(in_el.component_type);
            se[13] = in_el.interp_mode;
            psv.insert(psv.end(), se, se + 16u);
        }
        for (const auto& out_el : outs) {
            std::uint8_t se[16]{};
            se[8] = 1u;
            se[12] = static_cast<std::uint8_t>(out_el.component_type);
            psv.insert(psv.end(), se, se + 16u);
        }
    }

    std::vector<std::uint8_t> fssm(0x280u, 0u);
    std::memcpy(fssm.data(), "FSSM", 4u);
    const std::uint64_t inv = 0xDEADBEEFDEADBEEFULL;
    for (int i = 0; i < 12; ++i) {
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
        PushU32(fssm, (static_cast<std::uint32_t>(r.root_idx) << 16) |
                      (static_cast<std::uint32_t>(r.sgpr) << 8) | r.desc_dwords);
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
    const std::uint16_t ver_type = (stage == ShaderStage::Vertex) ? 1u : 0u;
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

    const auto isg1 = BuildSgn1(ins);
    const auto osg1 = BuildSgn1(outs);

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
    bool completed = SUCCEEDED(hr);
    if (completed && f->GetCompletedValue() < 1ULL)
        completed = ev && SUCCEEDED(f->SetEventOnCompletion(1ULL, ev)) && WaitForSingleObject(ev, 5000u) == WAIT_OBJECT_0;
    completed = completed && f->GetCompletedValue() == 1ULL && SUCCEEDED(nat_dev->GetDeviceRemovedReason());
    if (ev) CloseHandle(ev);
    f->Release();
    return completed;
}

bool SubmitWithIndependentQueue(ID3D12Device* native, void* dev, void* producer, void* const* sampled_lists) {
    Microsoft::WRL::ComPtr<IUnknown> consumer, empty_list;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
    Microsoft::WRL::ComPtr<ID3D12Fence> gate;
    const D3D12_COMMAND_QUEUE_DESC desc{D3D12_COMMAND_LIST_TYPE_COMPUTE};
    if (FAILED(native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) ||
        FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
            dev, &desc, xsx::d3d::kIidID3D12CommandQueue, reinterpret_cast<void**>(consumer.GetAddressOf()))) ||
        FAILED(Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
            dev, desc.Type, IID_PPV_ARGS(&allocator))) ||
        FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**)>(dev, 0x60)(
            dev, 0u, desc.Type, allocator.Get(), nullptr, xsx::d3d::kIidID3D12GraphicsCommandList,
            reinterpret_cast<void**>(empty_list.GetAddressOf()))) ||
        FAILED(Vtbl<HRESULT(WINAPI*)(void*)>(empty_list.Get(), 0x48)(empty_list.Get()))) return false;

    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(producer, 0x88)(producer, gate.Get(), 1))) return false;
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(producer, 0x50)(producer, 1, sampled_lists);
    void* independent_lists[] = {empty_list.Get()};
    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(consumer.Get(), 0x50)(consumer.Get(), 1, independent_lists);
    const bool independent = WaitQueueIdle(native, consumer.Get());
    // Always release the producer, including on a regression in the dependency.
    const auto released = gate->Signal(1);
    if (!independent) {
        std::fprintf(stderr, "[FAIL] Compute queue with no texture reads waited for an unrelated upload\n");
        if (SUCCEEDED(released)) (void)WaitQueueIdle(native, consumer.Get());
    }
    return independent && SUCCEEDED(released);
}

// BC7 Mode-6 Solid-Color-Block (16 Bytes): Mode 6 = Bit 6 (0x40), 7-Bit R/G/B/A + 1-Bit P, Indizes = 0.
void EncodeSolidBc7Mode6Block(std::uint8_t r8, std::uint8_t g8, std::uint8_t b8, std::uint8_t a8,
                              std::uint8_t out_block[16]) noexcept {
    std::memset(out_block, 0, 16u);
    std::uint64_t lo = 0ULL;
    std::size_t bit_pos = 0u;
    auto push_bits = [&](std::uint32_t val, std::size_t nbits) {
        for (std::size_t b = 0u; b < nbits; ++b) {
            if (((val >> b) & 1u) != 0u) {
                const std::size_t dst_b = bit_pos + b;
                if (dst_b < 64u) {
                    lo |= (1ULL << dst_b);
                } else {
                    out_block[8u + ((dst_b - 64u) >> 3)] |= static_cast<std::uint8_t>(1u << ((dst_b - 64u) & 7u));
                }
            }
        }
        bit_pos += nbits;
    };
    push_bits(1u << 6, 7u);
    const std::uint32_t r7 = r8 >> 1, g7 = g8 >> 1, b7 = b8 >> 1, a7 = a8 >> 1;
    const std::uint32_t p = a8 & 1u;
    push_bits(r7, 7u); push_bits(r7, 7u);
    push_bits(g7, 7u); push_bits(g7, 7u);
    push_bits(b7, 7u); push_bits(b7, 7u);
    push_bits(a7, 7u); push_bits(a7, 7u);
    push_bits(p, 1u);  push_bits(p, 1u);
    std::memcpy(out_block, &lo, 8u);
}

bool TestMathBijectionAndTSharpFixes() {
    // 1. T#-Roundtrip (HEIGHT >> 14, 16-Bit-WIDTH, pipe_bank_xor = 0x5A, max_mip = 10)
    std::uint32_t twords[8]{};
    EncodeGfx10TSharp2D(0x2701A000000ULL, 1024u, 512u, 1u, 3u, 7u,
                        DXGI_FORMAT_BC7_UNORM_SRGB, xsx::d3d::kGfx10Sw64KB_S_X, false,
                        twords, 0x5Au, 11u);
    DecodedGfx10ImageDesc dimg{};
    if (!DecodeGfx10TSharp(twords, dimg) ||
        dimg.width != 1024u || dimg.height != 512u ||
        dimg.image_base_va != 0x2701A000000ULL ||
        dimg.pipe_bank_xor != 0x5Au ||
        dimg.base_level != 3u || dimg.mip_levels != 7u ||
        dimg.max_mip != 10u || dimg.total_resource_mips != 11u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21 T# roundtrip mismatch: w=%u h=%u base=0x%llX pbx=0x%X mips=%u/%u\n",
                     dimg.width, dimg.height, static_cast<unsigned long long>(dimg.image_base_va),
                     dimg.pipe_bank_xor, dimg.base_level, dimg.total_resource_mips);
        return false;
    }

    // 2. Reverse-Mip-Offsets fuer 1024x512 BC7 (11 Mips, 64KB_S_X) -> +0x0, +0x10000, +0x20000, +0x40000
    xsx::d3d::Gfx10SurfaceLayout bc7_1024{};
    if (!xsx::d3d::ComputeGfx10SurfaceLayout(1024u, 512u, 1u, 11u, false,
                                             DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, bc7_1024) ||
        bc7_1024.first_mip_in_tail != 3u ||
        bc7_1024.mips[3].macro_block_offset != 0x0ULL ||
        bc7_1024.mips[10].macro_block_offset != 0x0ULL ||
        bc7_1024.mips[2].macro_block_offset != 0x10000ULL ||
        bc7_1024.mips[1].macro_block_offset != 0x20000ULL ||
        bc7_1024.mips[0].macro_block_offset != 0x40000ULL) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21 1024x512 BC7 reverse mip offsets mismatch: tail=%u m2=0x%llX m1=0x%llX m0=0x%llX\n",
                     bc7_1024.first_mip_in_tail,
                     static_cast<unsigned long long>(bc7_1024.mips[2].macro_block_offset),
                     static_cast<unsigned long long>(bc7_1024.mips[1].macro_block_offset),
                     static_cast<unsigned long long>(bc7_1024.mips[0].macro_block_offset));
        return false;
    }

    // 3. Erschoepfender F2-Bijektions-Test ueber alle 14 gekachelten Modi x 5 BPE-Klassen (0 Kollisionen!)
    const std::uint32_t modes[] = {1u, 2u, 5u, 6u, 9u, 10u, 17u, 18u, 21u, 22u, 24u, 25u, 26u, 27u};
    const DXGI_FORMAT fmts[] = {
        DXGI_FORMAT_R8_UNORM,
        DXGI_FORMAT_R16_UNORM,
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R32G32B32A32_UINT
    };
    std::vector<std::uint8_t> occupied;
    for (std::uint32_t sw : modes) {
        for (DXGI_FORMAT f : fmts) {
            xsx::d3d::Gfx10SurfaceLayout lay{};
            if (!xsx::d3d::ComputeGfx10SurfaceLayout(256u, 256u, 1u, 1u, false, f, sw, lay)) {
                std::fprintf(stderr, "[FAIL] PKT-21 layout failed for sw=%u fmt=%u\n", sw, static_cast<unsigned>(f));
                return false;
            }
            const std::size_t blk_bytes = static_cast<std::size_t>(1ULL << lay.block_size_log2);
            const std::uint32_t bpe = lay.fmt_info.bytes_per_element;
            occupied.assign(blk_bytes / bpe, 0u);

            for (std::uint32_t y = 0u; y < lay.blk_height_elems; ++y) {
                for (std::uint32_t x = 0u; x < lay.blk_width_elems; ++x) {
                    const std::uint64_t off = xsx::d3d::ComputeGfx10ElementByteOffset(lay, 0u, 0u, x, y, 0xA5u);
                    if (off + bpe > blk_bytes || (off % bpe) != 0ULL) {
                        std::fprintf(stderr, "[FAIL] PKT-21 OOB/unaligned offset=%llu sw=%u bpe=%u\n",
                                     static_cast<unsigned long long>(off), sw, bpe);
                        return false;
                    }
                    const std::size_t slot = static_cast<std::size_t>(off / bpe);
                    if (occupied[slot] != 0u) {
                        std::fprintf(stderr, "[FAIL] PKT-21 F2 collision at sw=%u bpe=%u (x=%u,y=%u)->slot=%zu\n",
                                     sw, bpe, x, y, slot);
                        return false;
                    }
                    occupied[slot] = 1u;
                }
            }
        }
    }

    // 4. Mip-Tail-Disjunktheit innerhalb des 64-KiB-Blocks fuer 1024x512 BC7 (Mips 3..10)
    occupied.assign(65536u / 16u, 0u);
    for (std::uint32_t m = bc7_1024.first_mip_in_tail; m < bc7_1024.total_mips; ++m) {
        const auto& ml = bc7_1024.mips[m];
        for (std::uint32_t y = 0u; y < ml.elem_height; ++y) {
            for (std::uint32_t x = 0u; x < ml.elem_width; ++x) {
                const std::uint64_t off = xsx::d3d::ComputeGfx10ElementByteOffset(bc7_1024, m, 0u, x, y, 0x5Au);
                const std::size_t slot = static_cast<std::size_t>(off / 16u);
                if (slot >= occupied.size() || occupied[slot] != 0u) {
                    std::fprintf(stderr, "[FAIL] PKT-21 MipTail overlap at mip=%u (%u,%u) off=0x%llX\n",
                                 m, x, y, static_cast<unsigned long long>(off));
                    return false;
                }
                occupied[slot] = 1u;
            }
        }
    }
    return true;
}

} // namespace

bool TestPkt21Gfx10DetilingAndUmaCache(const std::filesystem::path& bin_dir) {
    (void)bin_dir;
    if (!TestMathBijectionAndTSharpFixes()) {
        return false;
    }

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        std::fprintf(stderr, "[FAIL] PKT-21: D3D12XboxCreateDevice failed\n");
        return false;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev, 0x00)(
        dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag ? diag->GetNativeDevice() : nullptr;
    if (!diag || !nat_dev) {
        std::fprintf(stderr, "[FAIL] PKT-21: IXsxD3D12Diagnostics unavailable\n");
        return false;
    }
    diag->SetPsoAllowlistStage(3);

    // 1. MapViewOfFile3-basierter Placed CBV_SRV_UAV Heap mit 32.768 Slots (1 MiB -> Slot 20.000 > 8.192!)
    std::uintptr_t heap_pages = 16u;
    std::vector<std::uintptr_t> heap_pfns(heap_pages, 0u);
    if (!XMemAllocatePhysicalPages(0u, &heap_pages, heap_pfns.data())) {
        std::fprintf(stderr, "[FAIL] PKT-21: XMemAllocatePhysicalPages for placed heap failed\n");
        return false;
    }
    void* placed_heap_mem = XMemMapPhysicalPages(nullptr, heap_pages, heap_pfns.data());
    if (!placed_heap_mem) {
        std::fprintf(stderr, "[FAIL] PKT-21: XMemMapPhysicalPages for placed heap failed\n");
        return false;
    }
    std::memset(placed_heap_mem, 0, heap_pages * 65536u);

    struct PlacedHeapDescExt {
        D3D12_DESCRIPTOR_HEAP_DESC base;
        std::uint64_t placed_va;
        std::uint64_t placed_bytes;
    };

    PlacedHeapDescExt xhd{};
    xhd.base = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 32768u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    xhd.placed_va = reinterpret_cast<std::uint64_t>(placed_heap_mem);
    xhd.placed_bytes = static_cast<std::uint64_t>(heap_pages) * 65536ULL;

    void* cbv_heap = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
            dev, &xhd.base, xsx::d3d::kIidID3D12DescriptorHeap, &cbv_heap)) || !cbv_heap) {
        std::fprintf(stderr, "[FAIL] PKT-21: CreateDescriptorHeap (placed 32768) failed\n");
        return false;
    }

    // Point-Clamp Sampler Heap (Slot 0)
    void* samp_mem = XMemVirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
    std::memset(samp_mem, 0, 65536u);
    D3D12_SAMPLER_DESC pt_sd{};
    pt_sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    pt_sd.AddressU = pt_sd.AddressV = pt_sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    pt_sd.MaxAnisotropy = 1u;
    pt_sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    pt_sd.MaxLOD = D3D12_FLOAT32_MAX;
    EncodeGfx10SSharp(pt_sd, static_cast<std::uint32_t*>(samp_mem));

    PlacedHeapDescExt shd{};
    shd.base = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 64u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    shd.placed_va = reinterpret_cast<std::uint64_t>(samp_mem);
    shd.placed_bytes = 64ULL * 16ULL;
    void* samp_heap = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &shd.base, xsx::d3d::kIidID3D12DescriptorHeap, &samp_heap);

    // 2. Game RootSignature: Param 0 = SRV Table (t0, space1), Param 1 = 3x 32BitConstants (b500: slot, u_f32, v_f32)
    D3D12_DESCRIPTOR_RANGE1 srv_rng{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1u, 0u, 1u,
                                    D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE, 0u};
    D3D12_ROOT_PARAMETER1 rps[2]{};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[0].DescriptorTable = {1u, &srv_rng};
    rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rps[1].Constants = {500u, 0u, 3u};
    rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
    vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrs.Desc_1_1.NumParameters = 2u;
    vrs.Desc_1_1.pParameters = rps;
    vrs.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

    ID3DBlob* rs_blob = nullptr;
    if (FAILED(D3D12SerializeVersionedRootSignature(&vrs, &rs_blob, nullptr)) || !rs_blob) {
        std::fprintf(stderr, "[FAIL] PKT-21: D3D12SerializeVersionedRootSignature failed\n");
        return false;
    }
    ID3D12RootSignature* game_rs = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**)>(dev, 0x80)(
        dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
        __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&game_rs));
    rs_blob->Release();

    // 3. Scarlett FSSM VS + PS:
    //    s8 = Table0 (Basis 0), s9 = dyn_slot, s10 = u_f32, s11 = v_f32, s12 = SamplerHeap (kind=6)
    const std::vector<std::uint32_t> vs_isa = {
        EncVop2(27u, 1u, 0u, 129u),        // v_and_b32 v1, 1, v0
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

    const std::vector<std::uint32_t> ps_isa = {
        EncSop1(3u, 2u, 9u),               // s_mov_b32 s2, s9 (dyn_slot)
        EncSop1(3u, 9u, 128u),             // s_mov_b32 s9, 0
        EncSop1(3u, 40u, 12u),             // s_mov_b32 s40, s12 (SamplerHeap)
        EncSop1(3u, 41u, 128u),            // s_mov_b32 s41, 0
        EncSop2(30u, 1u, 2u, 128u + 5u),   // s_lshl_b32 s1, s2, 5 (dyn_slot * 32)
        EncSmem0(3u, 24u, 8u), EncSmem1(1u, 0u),      // s_load_dwordx8 s[24:31], s[8:9], s1
        EncSmem0(2u, 16u, 40u), EncSmem1(124u, 0u),   // s_load_dwordx4 s[16:19], s[40:41], 0x0 (PointClamp @ Slot 0)
        EncVop1(1u, 4u, 10u),              // v_mov_b32 v4, s10 (U)
        EncVop1(1u, 5u, 11u),              // v_mov_b32 v5, s11 (V)
        EncMimg0(39u, 0xFu, 1u), EncMimg1(4u, 8u, 24u / 4u, 16u / 4u), // image_sample_lz v[8:11], v[4:5], s[24:31], s[16:19]
        EncExp0(0u, 0xFu, false, true),
        EncExp1(8u, 9u, 10u, 11u),
        EncSopp(1u, 0)
    };

    const SignatureElement vs_in{"SV_VertexID", 0, 6, 1, 0, 1, 1, 0};
    const SignatureElement pos_el{"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 0};
    const SignatureElement rt_el{"SV_Target", 0, 64, 3, 0, 0xF, 0xF, 0};

    const auto vs_dxbc = BuildFssmDxbc(ShaderStage::Vertex, 4, 0x20u, {vs_in}, {pos_el}, {}, {}, {}, vs_isa);
    const std::vector<PsvBindSpec> ps_psv = {
        {2u, 0u, 500u, 13u},
        {3u, 1u, 0u, 2u},
    };
    const std::vector<RawRsrc> ps_rsrc = {
        {0x300u, 0u, 0u, 4u, 0u, 8u, 8u},
        {0x002u, 0u, 500u, 0u, 1u, 9u, 4u},
    };
    const std::vector<RawMeta> ps_meta = {
        {3u, 0u, 1u, 0u, 0x0008u},   // Table 0 @ s8
        {0u, 0u, 3u, 500u, 0x0109u}, // 3 RootConstants @ b500, root=1, s9..s11
        {6u, 0u, 1u, 0u, 0x000Cu},   // SamplerHeap @ s12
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

    void* gpso = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x50)(
            dev, &gpso_desc, xsx::d3d::kIidID3D12PipelineState, &gpso)) || !gpso) {
        std::fprintf(stderr, "[FAIL] PKT-21: CreateGraphicsPipelineState failed\n");
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    void* q = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    void* cl = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
        dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &q);
    Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
        dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**)>(dev, 0x60)(
        dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &cl);

    D3D12_HEAP_PROPERTIES def_hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rt_rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ULL, 8ULL, 8u, 1u, 1u,
                              DXGI_FORMAT_R8G8B8A8_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
                              D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    void* out_rt = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &def_hp, D3D12_HEAP_FLAG_NONE, &rt_rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
        nullptr, xsx::d3d::kIidID3D12Resource, &out_rt);

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
    void* rtv_heap = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
        dev, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
    const std::uint64_t rtv_base = Vtbl<std::uint64_t(WINAPI*)(void*)>(rtv_heap, 0x48)(rtv_heap);
    const UINT rtv_incr = nat_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    Vtbl<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(
        dev, out_rt, nullptr, rtv_base);

    D3D12_HEAP_PROPERTIES rb_hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rb_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, 256ULL * 8ULL, 1u, 1u, 1u,
                              DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    void* rb_buf = nullptr;
    Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
        dev, &rb_hp, D3D12_HEAP_FLAG_NONE, &rb_rd, D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, xsx::d3d::kIidID3D12Resource, &rb_buf);

    auto sample_slot_uv = [&](std::uint32_t slot_idx, float u, float v, std::uint8_t rgba_out[4],
                              void* pipeline = nullptr, bool check_independent_queue = false) -> bool {
        Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, pipeline ? pipeline : gpso, 0u);
        void* heaps[2] = {cbv_heap, samp_heap};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 2u, heaps);
        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x110)(cl, game_rs);
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t)>(cl, 0x120)(
            cl, 0u, reinterpret_cast<std::uint64_t>(placed_heap_mem));
        const std::uint32_t rcs[3] = {slot_idx, BitsF32(u), BitsF32(v)};
        Vtbl<void(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(cl, 0x140)(cl, 1u, 3u, rcs, 0u);

        const float clear_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{static_cast<SIZE_T>(rtv_base)};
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
        src_loc.pResource = static_cast<ID3D12Resource*>(out_rt);
        src_loc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src_loc.SubresourceIndex = 0u;
        Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                           const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
            cl, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);

        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        void* lists[1] = {cl};
        if (check_independent_queue) {
            if (!SubmitWithIndependentQueue(nat_dev, dev, q, lists)) return false;
        } else {
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, lists);
        }
        if (!WaitQueueIdle(nat_dev, q)) return false;

        std::uint8_t* px = nullptr;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(rb_buf, 0x40)(
                rb_buf, 0u, nullptr, reinterpret_cast<void**>(&px))) || !px) {
            return false;
        }
        std::memcpy(rgba_out, px, 4u);
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(rb_buf, 0x48)(rb_buf, 0u, nullptr);
        return true;
    };

    // =======================================================================
    // Subtest 2: BC7_UNORM_SRGB (256x256, 9 Mips, ADDR_SW_64KB_S_X=25, pbXor=0x5A)
    //            rein ueber rohen 32-Byte-T# an Slot 20.000 (> 8.192!)
    // =======================================================================
    xsx::d3d::Gfx10SurfaceLayout bc7_lay{};
    xsx::d3d::ComputeGfx10SurfaceLayout(256u, 256u, 1u, 9u, false,
                                        DXGI_FORMAT_BC7_UNORM_SRGB, xsx::d3d::kGfx10Sw64KB_S_X, bc7_lay);
    void* bc7_uma = XMemVirtualAlloc(nullptr, static_cast<SIZE_T>(bc7_lay.total_byte_size),
                                     MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
    std::memset(bc7_uma, 0, static_cast<std::size_t>(bc7_lay.total_byte_size));

    // Linke Haelfte Mip 0: sRGB (255, 188, 0, 255) -> Hardware-sRGB-Dekodierung auf G=188 ergibt Linear ~0.503 -> ~128!
    // Rechte Haelfte Mip 0: sRGB (0, 0, 255, 255) -> (0, 0, 255, 255)
    std::uint8_t blk_left[16]{}, blk_right[16]{}, blk_tail[16]{};
    EncodeSolidBc7Mode6Block(255u, 188u, 0u, 255u, blk_left);
    EncodeSolidBc7Mode6Block(0u, 0u, 255u, 255u, blk_right);
    EncodeSolidBc7Mode6Block(255u, 255u, 0u, 255u, blk_tail);

    std::vector<std::uint8_t> lin_mip0(64u * 64u * 16u, 0u);
    for (std::uint32_t by = 0u; by < 64u; ++by) {
        for (std::uint32_t bx = 0u; bx < 64u; ++bx) {
            std::memcpy(lin_mip0.data() + (by * 64u + bx) * 16u, (bx < 32u) ? blk_left : blk_right, 16u);
        }
    }
    xsx::d3d::SwizzleLinearToGfx10Cpu(bc7_lay, 0u, 0u, 0x5Au, lin_mip0.data(), 64u * 16u,
                                      bc7_uma, static_cast<std::size_t>(bc7_lay.total_byte_size));
    for (std::uint32_t m = 1u; m < 9u; ++m) {
        const auto& ml = bc7_lay.mips[m];
        std::vector<std::uint8_t> lin_m(ml.elem_width * ml.elem_height * 16u, 0u);
        for (std::size_t k = 0u; k < ml.elem_width * ml.elem_height; ++k) {
            std::memcpy(lin_m.data() + k * 16u, blk_tail, 16u);
        }
        xsx::d3d::SwizzleLinearToGfx10Cpu(bc7_lay, m, 0u, 0x5Au, lin_m.data(), ml.elem_width * 16u,
                                          bc7_uma, static_cast<std::size_t>(bc7_lay.total_byte_size));
    }

    std::uint32_t bc7_tsharp[8]{};
    EncodeGfx10TSharp2D(reinterpret_cast<std::uint64_t>(bc7_uma), 256u, 256u, 1u, 0u, 9u,
                        DXGI_FORMAT_BC7_UNORM_SRGB, xsx::d3d::kGfx10Sw64KB_S_X, false,
                        bc7_tsharp, 0x5Au, 9u);
    std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20000u * 32u, bc7_tsharp, 32u);

    std::uint8_t px_left[4]{}, px_right[4]{};
    if (!sample_slot_uv(20000u, 0.25f, 0.5f, px_left, nullptr, true) ||
        !sample_slot_uv(20000u, 0.75f, 0.5f, px_right)) {
        std::fprintf(stderr, "[FAIL] PKT-21: BC7 sample execution failed\n");
        return false;
    }
    if (px_left[0] != 255u || std::abs(static_cast<int>(px_left[1]) - 128) > 3 ||
        px_left[2] != 0u || px_left[3] != 255u ||
        px_right[0] != 0u || px_right[1] != 0u || px_right[2] != 255u || px_right[3] != 255u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21: BC7_SRGB 64KB_S_X @ Slot 20000 mismatch: left=(%u,%u,%u,%u) right=(%u,%u,%u,%u)\n",
                     px_left[0], px_left[1], px_left[2], px_left[3],
                     px_right[0], px_right[1], px_right[2], px_right[3]);
        return false;
    }

    // =======================================================================
    // An API-created texture view can be copied by value to the same active slot.
    // Two guest addresses with identical shapes must still return independent texels.
    auto* linear = static_cast<std::uint8_t*>(XMemVirtualAlloc(nullptr, 2 * 65536,
        MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE));
    if (!linear) return false;
    D3D12_RESOURCE_DESC linear_desc{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 4, 2, 1, 1,
        DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
    struct PlacedView { D3D12_SHADER_RESOURCE_VIEW_DESC srv; UINT64 va; } linear_view{};
    linear_view.srv.Format = linear_desc.Format;
    linear_view.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    linear_view.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    linear_view.srv.Texture2D.MipLevels = 1;
    const auto make_placed = Vtbl<void(WINAPI*)(void*, const D3D12_RESOURCE_DESC*, const PlacedView*, SIZE_T)>(dev, 0x230);
    for (UINT index = 0; index < 2; ++index) {
        auto* data = linear + index * 65536;
        const std::uint8_t color[4]{static_cast<std::uint8_t>(30 + index * 100), 219, 47, 255};
        for (UINT x = 0; x < 4; ++x) std::memcpy(data + 256 + 4 * x, color, 4);
        linear_view.va = reinterpret_cast<UINT64>(data);
        std::uint32_t temporary[8]{};
        make_placed(dev, &linear_desc, &linear_view, reinterpret_cast<SIZE_T>(temporary));
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20003u * 32u, temporary, sizeof(temporary));
        std::uint8_t actual[4]{};
        if (!sample_slot_uv(20003u, 0.5f, 0.75f, actual) || std::memcmp(actual, color, 4) != 0) {
            std::fprintf(stderr, "[FAIL] Placed SRV %u returned (%u,%u,%u,%u)\n",
                         index, actual[0], actual[1], actual[2], actual[3]);
            return false;
        }
    }
    std::printf("[PASS] API-created linear SRVs retain both guest addresses across a by-value slot overwrite\n");
    std::memset(static_cast<std::uint8_t*>(placed_heap_mem) + 20003u * 32u, 0, 32);
    std::array<std::uint8_t, 4> cleared_pixel{};
    if (!sample_slot_uv(20003u, 0.5f, 0.75f, cleared_pixel.data()) ||
        cleared_pixel != std::array<std::uint8_t, 4>{}) {
        std::fprintf(stderr, "[FAIL] Cleared guest descriptor still sampled (%u,%u,%u,%u)\n",
                     cleared_pixel[0], cleared_pixel[1], cleared_pixel[2], cleared_pixel[3]);
        return false;
    }
    std::printf("[PASS] Clearing a copied image descriptor removed the prior GPU binding\n");

    // Sample two Z slices of one 4 x 2 x 2 texture using the same guest API.
    auto volume_isa = ps_isa;
    auto sample = std::find(volume_isa.begin(), volume_isa.end(), EncMimg0(39u, 0xfu, 1u));
    if (sample == volume_isa.end()) return false;
    *sample = EncMimg0(39u, 0xfu, 2u);
    volume_isa.insert(sample, EncVop1(1u, 6u, 10u)); // W = U
    auto volume_bindings = ps_psv;
    volume_bindings[1].res_kind = 4; // PSV ResourceKind::Texture3D
    const auto volume_shader = BuildFssmDxbc(ShaderStage::Pixel, 5, 0u, {pos_el}, {rt_el},
                                             volume_bindings, ps_rsrc, ps_meta, volume_isa);
    auto volume_pso_desc = gpso_desc;
    volume_pso_desc.PS = {volume_shader.data(), volume_shader.size()};
    void* volume_pso = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x50)(
            dev, &volume_pso_desc, xsx::d3d::kIidID3D12PipelineState, &volume_pso)) || !volume_pso) return false;
    auto volume_desc = linear_desc;
    volume_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    volume_desc.DepthOrArraySize = 2;
    PlacedView volume_view{};
    volume_view.va = reinterpret_cast<UINT64>(linear);
    volume_view.srv.Format = volume_desc.Format;
    volume_view.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    volume_view.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    volume_view.srv.Texture3D.MipLevels = 1;
    for (unsigned z = 0; z < 2; ++z) {
        const std::array<std::uint8_t, 4> color{201, static_cast<std::uint8_t>(35 + z * 170), 92, 255};
        for (unsigned y = 0; y < 2; ++y)
            for (unsigned x = 0; x < 4; ++x) std::memcpy(linear + (z * 2 + y) * 256 + 4 * x, color.data(), 4);
    }
    make_placed(dev, &volume_desc, &volume_view, reinterpret_cast<SIZE_T>(placed_heap_mem) + 20004u * 32u);
    for (unsigned z = 0; z < 2; ++z) {
        std::array<std::uint8_t, 4> actual{};
        if (!sample_slot_uv(20004u, z ? 0.75f : 0.25f, 0.75f, actual.data(), volume_pso) ||
            actual != std::array<std::uint8_t, 4>{201, static_cast<std::uint8_t>(35 + z * 170), 92, 255}) {
            std::fprintf(stderr, "[FAIL] Placed volume slice %u returned (%u,%u,%u,%u)\n",
                         z, actual[0], actual[1], actual[2], actual[3]);
            return false;
        }
    }
    // AMD 4KB_S3 RGBA8 has 8x16x8 blocks. These offsets were evaluated
    // directly from the PAL 3D swizzle equations for x=z and y=7.
    volume_desc.Width = volume_desc.Height = volume_desc.DepthOrArraySize = 16;
    volume_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x105);
    auto* tiled_volume = linear + 65536;
    std::memset(tiled_volume, 0, 16384);
    constexpr UINT zs[]{1, 9, 15};
    constexpr UINT offsets[]{0x13c, 0x313c, 0x37fc};
    for (UINT i = 0; i < 3; ++i) {
        const std::array<BYTE, 4> texel{75, static_cast<BYTE>(zs[i] * 15), 183, 255};
        std::memcpy(tiled_volume + offsets[i], texel.data(), texel.size());
    }
    volume_view.va = reinterpret_cast<UINT64>(tiled_volume);
    make_placed(dev, &volume_desc, &volume_view, reinterpret_cast<SIZE_T>(placed_heap_mem) + 20004u * 32u);
    for (const UINT z : zs) {
        std::array<BYTE, 4> actual{};
        if (!sample_slot_uv(20004u, (float(z) + 0.5f) / 16, 7.5f / 16, actual.data(), volume_pso) ||
            actual != std::array<BYTE, 4>{75, static_cast<BYTE>(z * 15), 183, 255}) {
            std::fprintf(stderr, "[FAIL] Thick 4KB_S3 volume slice %u returned (%u,%u,%u,%u)\n",
                         z, actual[0], actual[1], actual[2], actual[3]);
            return false;
        }
    }
    std::printf("[PASS] Thick 4KB_S3 volume matches three independent addresses on two depth block layers\n");
    // 16^3 RGBA8 packs mips 1..4 into the first 4 KiB. PAL places the
    // one-texel mip at (0,4,0), byte 0x100 for the standard 3D equation.
    volume_desc.MipLevels = 5;
    volume_view.srv.Texture3D.MostDetailedMip = 4;
    const std::array<BYTE, 4> tail_pixel{251, 117, 62, 255};
    std::memcpy(tiled_volume + 0x100, tail_pixel.data(), 4);
    make_placed(dev, &volume_desc, &volume_view, reinterpret_cast<SIZE_T>(placed_heap_mem) + 20004u * 32u);
    std::array<BYTE, 4> sampled_tail{};
    if (!sample_slot_uv(20004u, 0.5f, 0.5f, sampled_tail.data(), volume_pso) || sampled_tail != tail_pixel) {
        std::fprintf(stderr, "[FAIL] Thick volume final mip returned (%u,%u,%u,%u)\n",
                     sampled_tail[0], sampled_tail[1], sampled_tail[2], sampled_tail[3]);
        return false;
    }
    std::printf("[PASS] A five-mip thick texture samples its one-texel tail through a rebased 3D SRV\n");
    Vtbl<ULONG(WINAPI*)(void*)>(volume_pso, 0x10)(volume_pso);
    std::printf("[PASS] Both depth slices of a linear placed volume returned their expected GPU texels\n");

    // Materialize ten independent 4 MiB guest textures before the first
    // submission. Wrapping the former 32 MiB rings overwrote textures 0 and 1.
    constexpr UINT side = 1024, count = 10, slot_start = 20100;
    constexpr SIZE_T texels = SIZE_T(side) * side;
    auto* streamed = static_cast<UINT*>(XMemVirtualAlloc(nullptr, count * texels * sizeof(UINT),
        MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
    if (!streamed) return false;
    auto large_desc = linear_desc;
    large_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x105);
    large_desc.Width = large_desc.Height = side;
    for (UINT i = 0; i < count; ++i) {
        std::fill_n(streamed + i * texels, texels, 0xff9b3400u | (i + 15u));
        auto view = linear_view;
        view.va = reinterpret_cast<UINT64>(streamed + i * texels);
        make_placed(dev, &large_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + i) * 32u);
    }
    for (UINT i = 0; i < count; ++i) {
        std::array<BYTE, 4> pixel{};
        if (!sample_slot_uv(slot_start + i, 0.25f, 0.5f, pixel.data()) ||
            pixel != std::array<BYTE, 4>{static_cast<BYTE>(i + 15), 0x34, 0x9b, 0xff}) {
            std::fprintf(stderr, "[FAIL] Batched texture %u sampled (%u,%u,%u,%u)\n", i, pixel[0], pixel[1], pixel[2], pixel[3]);
            return false;
        }
    }
    std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32, 0, count * 32);
    XMemFree(streamed, 0);
    std::printf("[PASS] All ten distinct tiled textures survived one 40 MiB upload and detile batch\n");

    // Even 4-KiB placements cross a 256-KiB heap boundary in this batch.
    constexpr UINT small_count = 67, small_stride = 1024;
    auto* small_sources = static_cast<BYTE*>(XMemVirtualAlloc(nullptr, small_count * small_stride,
        MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
    if (!small_sources) return false;
    for (UINT i = 0; i < small_count; ++i) {
        auto* source = small_sources + i * small_stride;
        const std::array<BYTE, 4> color{static_cast<BYTE>(i + 1), 107, 193, 255};
        for (UINT x = 0; x < 4; ++x) std::memcpy(source + 256 + 4 * x, color.data(), 4);
        auto view = linear_view;
        view.va = reinterpret_cast<UINT64>(source);
        make_placed(dev, &linear_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + i) * 32u);
    }
    for (UINT i = 0; i < small_count; ++i) {
        std::array<BYTE, 4> actual{};
        if (!sample_slot_uv(slot_start + i, 0.5f, 0.75f, actual.data()) ||
            actual != std::array<BYTE, 4>{static_cast<BYTE>(i + 1), 107, 193, 255}) {
            std::fprintf(stderr, "[FAIL] Small texture %u sampled (%u,%u,%u,%u)\n", i, actual[0], actual[1], actual[2], actual[3]);
            return false;
        }
    }
    std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32, 0, small_count * 32);
    XMemFree(small_sources, 0);
    std::printf("[PASS] All 67 small textures retained independent GPU texels across heap boundaries\n");

    // Subtest 3: GpuAuthoritative-Schutz fuer implizites Placed-RenderTarget
    // =======================================================================
    void* rt_uma = XMemVirtualAlloc(nullptr, 65536u, MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
    std::memset(rt_uma, 0, 65536u); // Genulltes XMem!

    D3D12_RESOURCE_DESC1 placed_rt_desc1{};
    placed_rt_desc1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    placed_rt_desc1.Width = 64ULL;
    placed_rt_desc1.Height = 64u;
    placed_rt_desc1.DepthOrArraySize = 1u;
    placed_rt_desc1.MipLevels = 1u;
    placed_rt_desc1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    placed_rt_desc1.SampleDesc = {1u, 0u};
    placed_rt_desc1.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    placed_rt_desc1.Flags = D3D12_RESOURCE_FLAG_NONE; // Kein explizites ALLOW_RENDER_TARGET im Gast-Desc!

    void* placed_rt = nullptr;
    if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t,
                                     const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0x428)(
            dev, reinterpret_cast<std::uint64_t>(rt_uma), &placed_rt_desc1, 0u, nullptr,
            xsx::d3d::kIidID3D12Resource, &placed_rt)) || !placed_rt) {
        std::fprintf(stderr, "[FAIL] PKT-21: CreatePlacedResourceX failed\n");
        return false;
    }

    const std::uint64_t placed_rtv_h = rtv_base + rtv_incr;
    Vtbl<void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t)>(dev, 0xA0)(
        dev, placed_rt, nullptr, placed_rtv_h);

    Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
    Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
    const FLOAT bright_green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
    Vtbl<void(WINAPI*)(void*, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT*, UINT, const D3D12_RECT*)>(
        cl, 0x1A0)(cl, D3D12_CPU_DESCRIPTOR_HANDLE{static_cast<SIZE_T>(placed_rtv_h)}, bright_green, 0u, nullptr);
    Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
    {
        void* cls[1] = {cl};
        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cls);
        WaitQueueIdle(nat_dev, q);
    }

    std::uint32_t rt_tsharp[8]{};
    EncodeGfx10TSharp2D(reinterpret_cast<std::uint64_t>(rt_uma), 64u, 64u, 1u, 0u, 1u,
                        DXGI_FORMAT_R8G8B8A8_UNORM, xsx::d3d::kGfx10Sw64KB_R_X, false,
                        rt_tsharp, 0x77u, 1u);
    std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20005u * 32u, rt_tsharp, 32u);

    std::uint8_t px_green[4]{};
    if (!sample_slot_uv(20005u, 0.5f, 0.5f, px_green) ||
        px_green[0] != 0u || px_green[1] != 255u || px_green[2] != 0u || px_green[3] != 255u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21: GpuAuthoritative RT protection failed: got (%u,%u,%u,%u), expected (0,255,0,255)\n",
                     px_green[0], px_green[1], px_green[2], px_green[3]);
        return false;
    }

    // =======================================================================
    // Subtest 4: SFS Inkrementelles Mip-Streaming (1 Page MipTail -> +5 Pages Mip 1..0 ohne T#-Update!)
    // =======================================================================
    xsx::d3d::Gfx10SurfaceLayout sfs_lay{};
    xsx::d3d::ComputeGfx10SurfaceLayout(256u, 256u, 1u, 9u, false,
                                        DXGI_FORMAT_R8G8B8A8_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, sfs_lay);
    void* sfs_aperture = XMemVirtualAlloc(nullptr, 0x80000u, MEM_RESERVE, 0u, PAGE_NOACCESS);
    const auto sfs_base_va = reinterpret_cast<std::uint64_t>(sfs_aperture);

    std::uintptr_t sfs_pages = 6u;
    std::uintptr_t sfs_pfns[6]{};
    XMemAllocatePhysicalPages(0u, &sfs_pages, sfs_pfns);

    std::vector<std::uint8_t> tail_page(65536u, 0u);
    {
        std::vector<std::uint32_t> mip2_lin(64u * 64u, 0xFFFF8000u); // RGBA = (0, 128, 255, 255)
        xsx::d3d::SwizzleLinearToGfx10Cpu(sfs_lay, 2u, 0u, 0x33u, mip2_lin.data(), 64u * 4u,
                                          tail_page.data(), tail_page.size());
    }
    XMemWritePhysicalPages(&sfs_pfns[0], 0u, tail_page.data(), 65536u);
    void* tail_va_arr[1] = {sfs_aperture};
    XMemMapPhysicalPagesScatter(tail_va_arr, 1u, &sfs_pfns[0]);

    std::uint32_t sfs_tsharp[8]{};
    EncodeGfx10TSharp2D(sfs_base_va, 256u, 256u, 1u, 0u, 9u,
                        DXGI_FORMAT_R8G8B8A8_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, false,
                        sfs_tsharp, 0x33u, 9u);
    std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20010u * 32u, sfs_tsharp, 32u);

    std::uint8_t px_sfs_low[4]{};
    if (!sample_slot_uv(20010u, 0.5f, 0.5f, px_sfs_low) ||
        px_sfs_low[0] != 0u || px_sfs_low[1] != 128u || px_sfs_low[2] != 255u || px_sfs_low[3] != 255u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21: SFS tail-only clamp failed: got (%u,%u,%u,%u), expected (0,128,255,255)\n",
                     px_sfs_low[0], px_sfs_low[1], px_sfs_low[2], px_sfs_low[3]);
        return false;
    }

    // Mappe jetzt Mip 1 (+0x10000) & Mip 0 (+0x20000..+0x60000) OHNE den T# an Slot 20.010 zu aendern!
    {
        std::vector<std::uint8_t> full_slice(static_cast<std::size_t>(sfs_lay.slice_byte_size), 0u);
        std::memcpy(full_slice.data(), tail_page.data(), 65536u);
        std::vector<std::uint32_t> mip1_lin(128u * 128u, 0xFF0080FFu);
        std::vector<std::uint32_t> mip0_lin(256u * 256u, 0xFFC800FFu); // RGBA = (255, 0, 200, 255)
        xsx::d3d::SwizzleLinearToGfx10Cpu(sfs_lay, 1u, 0u, 0x33u, mip1_lin.data(), 128u * 4u,
                                          full_slice.data(), full_slice.size());
        xsx::d3d::SwizzleLinearToGfx10Cpu(sfs_lay, 0u, 0u, 0x33u, mip0_lin.data(), 256u * 4u,
                                          full_slice.data(), full_slice.size());
        XMemWritePhysicalPages(&sfs_pfns[1], 0u, full_slice.data() + 0x10000u, 5u * 65536u);
    }
    void* hi_va_arr[5] = {
        reinterpret_cast<void*>(sfs_base_va + 0x10000ULL),
        reinterpret_cast<void*>(sfs_base_va + 0x20000ULL),
        reinterpret_cast<void*>(sfs_base_va + 0x30000ULL),
        reinterpret_cast<void*>(sfs_base_va + 0x40000ULL),
        reinterpret_cast<void*>(sfs_base_va + 0x50000ULL),
    };
    XMemMapPhysicalPagesScatter(hi_va_arr, 5u, &sfs_pfns[1]);

    std::uint8_t px_sfs_hi[4]{};
    if (!sample_slot_uv(20010u, 0.5f, 0.5f, px_sfs_hi) ||
        px_sfs_hi[0] != 255u || px_sfs_hi[1] != 0u || px_sfs_hi[2] != 200u || px_sfs_hi[3] != 255u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21: SFS incremental high-res mip upgrade failed: got (%u,%u,%u,%u), expected (255,0,200,255)\n",
                     px_sfs_hi[0], px_sfs_hi[1], px_sfs_hi[2], px_sfs_hi[3]);
        return false;
    }

    // Remove a middle page of mip 0 while a newer page is still mapped. The
    // maximum range epoch is unchanged, but the existing SRV must now sample mip 1.
    std::uintptr_t zero_pfns[6]{};
    if (!XMemMapPhysicalPagesScatter(hi_va_arr + 1, 1, zero_pfns)) return false;
    auto expect_sfs = [&](std::array<std::uint8_t, 4> expected) {
        std::array<std::uint8_t, 4> actual{};
        if (sample_slot_uv(20010u, 0.5f, 0.5f, actual.data()) && actual == expected) return true;
        std::fprintf(stderr, "[FAIL] Changed SFS mapping returned (%u,%u,%u,%u) expected (%u,%u,%u,%u)\n",
                     actual[0], actual[1], actual[2], actual[3], expected[0], expected[1], expected[2], expected[3]);
        return false;
    };
    if (!expect_sfs({255, 128, 0, 255})) return false;
    void* all_sfs_vas[6] = {sfs_aperture, hi_va_arr[0], hi_va_arr[1], hi_va_arr[2], hi_va_arr[3], hi_va_arr[4]};
    if (!XMemMapPhysicalPagesScatter(all_sfs_vas, 6, zero_pfns) || !expect_sfs({0, 0, 0, 0})) return false;
    if (!XMemMapPhysicalPagesScatter(tail_va_arr, 1, sfs_pfns) || !expect_sfs({0, 128, 255, 255})) return false;
    std::printf("[PASS] Existing SRV tracks partial unmap, full unmap, and remap\n");

    const auto& tel = xsx::GlobalTelemetry();
    const std::uint64_t uma_cached = tel.uma_textures_cached.load(std::memory_order_relaxed);
    const std::uint64_t uma_detiled = tel.uma_mips_detiled.load(std::memory_order_relaxed);
    const std::uint64_t uma_auth = tel.uma_gpu_auth_binds.load(std::memory_order_relaxed);
    const std::uint64_t uma_clamp = tel.uma_sfs_clamped_views.load(std::memory_order_relaxed);

    // Cleanup
    XMemMapPhysicalPagesScatter(tail_va_arr, 1u, zero_pfns);
    XMemFreePhysicalPages(6u, sfs_pfns);
    XMemFree(rt_uma, 0ULL);
    XMemFree(bc7_uma, 0ULL);
    XMemFree(linear, 0ULL);
    XMemFree(samp_mem, 0ULL);

    Vtbl<ULONG(WINAPI*)(void*)>(placed_rt, 0x10)(placed_rt);
    Vtbl<ULONG(WINAPI*)(void*)>(rb_buf, 0x10)(rb_buf);
    Vtbl<ULONG(WINAPI*)(void*)>(out_rt, 0x10)(out_rt);
    Vtbl<ULONG(WINAPI*)(void*)>(rtv_heap, 0x10)(rtv_heap);
    Vtbl<ULONG(WINAPI*)(void*)>(cl, 0x10)(cl);
    alloc->Release();
    Vtbl<ULONG(WINAPI*)(void*)>(q, 0x10)(q);
    Vtbl<ULONG(WINAPI*)(void*)>(gpso, 0x10)(gpso);
    game_rs->Release();
    Vtbl<ULONG(WINAPI*)(void*)>(samp_heap, 0x10)(samp_heap);
    Vtbl<ULONG(WINAPI*)(void*)>(cbv_heap, 0x10)(cbv_heap);
    diag->Release();
    Vtbl<ULONG(WINAPI*)(void*)>(dev, 0x10)(dev);

    if (uma_cached < 2u || uma_detiled < 18u || uma_auth < 1u || uma_clamp < 1u) {
        std::fprintf(stderr,
                     "[FAIL] PKT-21: Unexpected UMA telemetry cached=%llu detiled=%llu auth=%llu clamp=%llu\n",
                     static_cast<unsigned long long>(uma_cached),
                     static_cast<unsigned long long>(uma_detiled),
                     static_cast<unsigned long long>(uma_auth),
                     static_cast<unsigned long long>(uma_clamp));
        return false;
    }

    std::printf(
        "[PASS] PKT-21 gfx10 F2 Bijection (14 modes x 5 BPE, 0 collisions) + BC7_SRGB 64KB_S_X @ Slot 20000 + "
        "GpuAuthoritative RT + SFS Mip-Streaming verified (cached=%llu detiled=%llu auth=%llu clamp=%llu)\n",
        static_cast<unsigned long long>(uma_cached),
        static_cast<unsigned long long>(uma_detiled),
        static_cast<unsigned long long>(uma_auth),
        static_cast<unsigned long long>(uma_clamp));
    return true;
}

} // namespace xsx::shader
