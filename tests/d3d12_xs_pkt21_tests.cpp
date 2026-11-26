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
#include <string_view>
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
    D3D12_DESCRIPTOR_RANGE1 srv_rng{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0u, 1u,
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

    wchar_t warp_env[8]{};
    const bool force_warp = (GetEnvironmentVariableW(L"XSX_FORCE_WARP", warp_env, 8u) == 1u && warp_env[0] == L'1');
    std::uint8_t px_left[4]{}, px_right[4]{};
    if (!sample_slot_uv(20000u, 0.25f, 0.5f, px_left, nullptr, !force_warp) ||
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

    // Regression test for ascending single-submission tiled footprints (2048x768 = 6 MiB,
    // 2048x896 = 7 MiB, 2048x1024 = 8 MiB -> 21 MiB total) right when free_scratch_ only
    // holds a 2 MiB page from the small BC7/volume tests above: verify exact GPU sampling
    // AND peak live DEFAULT scratch == 8 MiB (1 page) instead of 6 + 7 + 8 (+ 2) MiB!
    {
        constexpr UINT asc_slot = 20100u, asc_width = 2048u;
        constexpr std::array<UINT, 3> asc_heights{768u, 896u, 1024u};
        SIZE_T asc_total_texels = 0;
        for (UINT h : asc_heights) asc_total_texels += SIZE_T(asc_width) * h;

        auto* asc_uma = static_cast<UINT*>(XMemVirtualAlloc(
            nullptr, asc_total_texels * sizeof(UINT), MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
        if (!asc_uma) return false;

        diag->ResetDetilerScratchPeakTelemetry();
        auto asc_desc = linear_desc;
        asc_desc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x105);
        asc_desc.Width = asc_width;
        UINT* asc_ptr = asc_uma;
        for (UINT i = 0; i < 3u; ++i) {
            const SIZE_T n_tex = SIZE_T(asc_width) * asc_heights[i];
            std::fill_n(asc_ptr, n_tex, 0xff337700u | (0xA1u + i * 19u));
            asc_desc.Height = asc_heights[i];
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(asc_ptr);
            make_placed(dev, &asc_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (asc_slot + i) * 32u);
            asc_ptr += n_tex;
        }
        for (UINT i = 0; i < 3u; ++i) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(asc_slot + i, 0.75f, 0.875f, px.data()) ||
                px != std::array<BYTE, 4>{static_cast<BYTE>(0xA1u + i * 19u), 0x77, 0x33, 0xff}) {
                std::fprintf(stderr, "[FAIL] Ascending 2048x%u texture sampled (%u,%u,%u,%u)\n",
                             asc_heights[i], px[0], px[1], px[2], px[3]);
                XMemFree(asc_uma, 0);
                return false;
            }
        }
        xsx::d3d::XsxDetilerScratchTelemetry asc_st{};
        diag->GetDetilerScratchTelemetry(&asc_st);
        if (asc_st.peak_live_bytes != (8ULL << 20) || asc_st.peak_live_pages != 1ULL || asc_st.created_pages != 1ULL) {
            std::fprintf(stderr,
                         "[FAIL] Ascending 6/7/8 MiB batch scratch peak=%llu B (pages=%llu, created=%llu), expected 8388608 B (1 page)\n",
                         static_cast<unsigned long long>(asc_st.peak_live_bytes),
                         static_cast<unsigned long long>(asc_st.peak_live_pages),
                         static_cast<unsigned long long>(asc_st.created_pages));
            XMemFree(asc_uma, 0);
            return false;
        }
        std::memset(static_cast<BYTE*>(placed_heap_mem) + asc_slot * 32, 0, 3 * 32);
        XMemFree(asc_uma, 0);
        std::printf("[PASS] Ascending 6/7/8 MiB (2048x768/896/1024) single-submit peaked at 8 MiB (1 page)\n");
    }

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

    // Verify bounded 8 MiB scratch window handles an oversized 16 MiB (2048x2048 RGBA8) footprint
    // sandwiched between 4 MiB (1024x1024 RGBA8) tiled textures plus a 2x2 BC7 sub-block tail mip.
    {
        std::uint32_t bc7_tail_tsharp[8]{};
        EncodeGfx10TSharp2D(reinterpret_cast<std::uint64_t>(bc7_uma), 256u, 256u, 1u, 7u, 8u,
                            DXGI_FORMAT_BC7_UNORM_SRGB, xsx::d3d::kGfx10Sw64KB_S_X, false,
                            bc7_tail_tsharp, 0x5Au, 9u);
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20001u * 32u, bc7_tail_tsharp, 32u);

        constexpr SIZE_T over_texels = 2048ULL * 2048ULL;
        constexpr SIZE_T total_mixed_texels = 4ULL * texels + over_texels;
        auto* mixed_uma = static_cast<UINT*>(XMemVirtualAlloc(nullptr, total_mixed_texels * sizeof(UINT),
            MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
        if (!mixed_uma) return false;

        UINT* cur_uma = mixed_uma;
        for (UINT i = 0; i < 5; ++i) {
            const bool is_over = (i == 2);
            const SIZE_T n_tex = is_over ? over_texels : texels;
            std::fill_n(cur_uma, n_tex, 0xff44a200u | (0x50u + i * 17u));
            auto desc_i = large_desc;
            desc_i.Width = desc_i.Height = is_over ? 2048u : 1024u;
            auto view_i = linear_view;
            view_i.va = reinterpret_cast<UINT64>(cur_uma);
            make_placed(dev, &desc_i, &view_i, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + i) * 32u);
            cur_uma += n_tex;
        }
        for (UINT i = 0; i < 5; ++i) {
            std::array<BYTE, 4> pixel{};
            if (!sample_slot_uv(slot_start + i, 0.5f, 0.5f, pixel.data()) ||
                pixel != std::array<BYTE, 4>{static_cast<BYTE>(0x50u + i * 17u), 0xa2, 0x44, 0xff}) {
                std::fprintf(stderr, "[FAIL] Mixed-window texture %u sampled (%u,%u,%u,%u)\n",
                             i, pixel[0], pixel[1], pixel[2], pixel[3]);
                return false;
            }
        }
        std::uint8_t px_tail[4]{};
        if (!sample_slot_uv(20001u, 0.5f, 0.5f, px_tail) ||
            px_tail[0] != 255u || px_tail[1] != 255u || px_tail[2] != 0u || px_tail[3] != 255u) {
            std::fprintf(stderr, "[FAIL] BC7 2x2 sub-block tail mip sampled (%u,%u,%u,%u)\n",
                         px_tail[0], px_tail[1], px_tail[2], px_tail[3]);
            return false;
        }
        std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32, 0, 5 * 32);
        std::memset(static_cast<BYTE*>(placed_heap_mem) + 20001u * 32u, 0, 32);
        XMemFree(mixed_uma, 0);
        std::printf("[PASS] Bounded 8 MiB scratch window preserved 4 MiB + oversized 16 MiB + 4 MiB batch and BC7 2x2 tail mip\n");
    }

    // Bounded scratch window + oversized single footprint (16 MiB > 8 MiB window) + BC7 packed mip tail
    // in a single submission must preserve pre-oversized, oversized, and post-oversized texels.
    {
        constexpr UINT over_side = 2048;
        constexpr SIZE_T over_texels = SIZE_T(over_side) * over_side;
        constexpr SIZE_T sub_texels = SIZE_T(side) * side;
        auto* mix_mem = static_cast<UINT*>(XMemVirtualAlloc(
            nullptr, (4 * sub_texels + over_texels) * sizeof(UINT), MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
        if (!mix_mem) return false;
        UINT* p = mix_mem;
        for (UINT i = 0; i < 2; ++i) {
            std::fill_n(p, sub_texels, 0xff226600u | (0x40u + i));
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(p);
            make_placed(dev, &large_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + i) * 32u);
            p += sub_texels;
        }
        auto over_desc = large_desc;
        over_desc.Width = over_desc.Height = over_side;
        std::fill_n(p, over_texels, 0xffcc5577u);
        {
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(p);
            make_placed(dev, &over_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + 2) * 32u);
            p += over_texels;
        }
        for (UINT i = 0; i < 2; ++i) {
            std::fill_n(p, sub_texels, 0xff88aa00u | (0x90u + i));
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(p);
            make_placed(dev, &large_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + 3 + i) * 32u);
            p += sub_texels;
        }
        const std::array<std::array<BYTE, 4>, 5> expected_mix{{
            {0x40, 0x66, 0x22, 0xff},
            {0x41, 0x66, 0x22, 0xff},
            {0x77, 0x55, 0xcc, 0xff},
            {0x90, 0xaa, 0x88, 0xff},
            {0x91, 0xaa, 0x88, 0xff},
        }};
        for (UINT i = 0; i < 5; ++i) {
            std::array<BYTE, 4> pixel{};
            if (!sample_slot_uv(slot_start + i, 0.5f, 0.5f, pixel.data()) || pixel != expected_mix[i]) {
                std::fprintf(stderr, "[FAIL] Oversized/windowed texture %u sampled (%u,%u,%u,%u)\n",
                             i, pixel[0], pixel[1], pixel[2], pixel[3]);
                XMemFree(mix_mem, 0);
                return false;
            }
        }
        std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32, 0, 5 * 32);
        XMemFree(mix_mem, 0);
        std::printf("[PASS] Bounded detiler scratch window preserved pre, 16 MiB oversized, and post textures\n");
    }

    // Mix an oversized 16 MiB (2048x2048 RGBA8) footprint with six 4 MiB textures and a
    // rebased packed-tail BC7 view in one batch to exercise bounded scratch group flushes.
    {
        constexpr UINT pre_post = 6;
        constexpr SIZE_T huge_texels = 2048ULL * 2048ULL;
        const SIZE_T mix_bytes = (pre_post * texels + huge_texels) * sizeof(UINT);
        auto* mix_mem = static_cast<UINT*>(XMemVirtualAlloc(nullptr, mix_bytes,
            MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
        if (!mix_mem) return false;

        UINT* cur_ptr = mix_mem;
        for (UINT i = 0; i < 3; ++i, cur_ptr += texels) {
            std::fill_n(cur_ptr, texels, 0xff226600u | (0x40u + i));
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(cur_ptr);
            make_placed(dev, &large_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + i) * 32u);
        }
        auto huge_desc = large_desc;
        huge_desc.Width = huge_desc.Height = 2048;
        std::fill_n(cur_ptr, huge_texels, 0xff77bbddU);
        {
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(cur_ptr);
            make_placed(dev, &huge_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + 3u) * 32u);
        }
        cur_ptr += huge_texels;
        for (UINT i = 0; i < 3; ++i, cur_ptr += texels) {
            std::fill_n(cur_ptr, texels, 0xff448800u | (0x90u + i));
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(cur_ptr);
            make_placed(dev, &large_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + 4u + i) * 32u);
        }
        std::uint32_t tail_bc7_tsharp[8]{};
        EncodeGfx10TSharp2D(reinterpret_cast<std::uint64_t>(bc7_uma), 256u, 256u, 1u, 6u, 8u,
                            DXGI_FORMAT_BC7_UNORM_SRGB, xsx::d3d::kGfx10Sw64KB_S_X, false,
                            tail_bc7_tsharp, 0x5Au, 9u);
        std::memcpy(static_cast<BYTE*>(placed_heap_mem) + (slot_start + 7u) * 32u, tail_bc7_tsharp, 32u);

        for (UINT i = 0; i < 3; ++i) {
            std::array<BYTE, 4> pixel{};
            if (!sample_slot_uv(slot_start + i, 0.5f, 0.5f, pixel.data()) ||
                pixel != std::array<BYTE, 4>{static_cast<BYTE>(0x40u + i), 0x66, 0x22, 0xff}) {
                std::fprintf(stderr, "[FAIL] Pre-oversized texture %u sampled (%u,%u,%u,%u)\n", i, pixel[0], pixel[1], pixel[2], pixel[3]);
                return false;
            }
        }
        {
            std::array<BYTE, 4> pixel{};
            if (!sample_slot_uv(slot_start + 3u, 0.75f, 0.75f, pixel.data()) ||
                pixel != std::array<BYTE, 4>{0xdd, 0xbb, 0x77, 0xff}) {
                std::fprintf(stderr, "[FAIL] Oversized 16 MiB texture sampled (%u,%u,%u,%u)\n", pixel[0], pixel[1], pixel[2], pixel[3]);
                return false;
            }
        }
        for (UINT i = 0; i < 3; ++i) {
            std::array<BYTE, 4> pixel{};
            if (!sample_slot_uv(slot_start + 4u + i, 0.25f, 0.25f, pixel.data()) ||
                pixel != std::array<BYTE, 4>{static_cast<BYTE>(0x90u + i), 0x88, 0x44, 0xff}) {
                std::fprintf(stderr, "[FAIL] Post-oversized texture %u sampled (%u,%u,%u,%u)\n", i, pixel[0], pixel[1], pixel[2], pixel[3]);
                return false;
            }
        }
        {
            std::array<BYTE, 4> tail_px{};
            if (!sample_slot_uv(slot_start + 7u, 0.5f, 0.5f, tail_px.data()) ||
                tail_px[0] != 255u || tail_px[1] != 255u || tail_px[2] != 0u || tail_px[3] != 255u) {
                std::fprintf(stderr, "[FAIL] Packed BC7 tail mip sampled (%u,%u,%u,%u)\n", tail_px[0], tail_px[1], tail_px[2], tail_px[3]);
                return false;
            }
        }
        std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32, 0, 8 * 32);
        XMemFree(mix_mem, 0);
        std::printf("[PASS] Oversized 16 MiB footprint, bounded 4 MiB neighbors, and BC7 mip-tail view verified\n");
    }

    // Verify bounded 8-MiB scratch window reuse across pre-oversized 4 MiB textures,
    // an oversized 16 MiB (2048x2048) single-mip footprint, post-oversized 4 MiB textures,
    // and a sub-block 2x2 BC7 packed tail mip (mip 7 of bc7_uma) in a single submission.
    {
        constexpr UINT pre_post = 4u, over_side = 2048u;
        constexpr SIZE_T over_texels = SIZE_T(over_side) * over_side;
        const SIZE_T total_u32 = (2u * pre_post * texels) + over_texels;
        auto* mixed_uma = static_cast<UINT*>(XMemVirtualAlloc(
            nullptr, total_u32 * sizeof(UINT), MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
        if (!mixed_uma) return false;

        UINT* cursor = mixed_uma;
        for (UINT i = 0; i < pre_post; ++i, cursor += texels) {
            std::fill_n(cursor, texels, 0xff218800u | (0x10u + i));
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(cursor);
            make_placed(dev, &large_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + i) * 32u);
        }
        auto over_desc = large_desc;
        over_desc.Width = over_desc.Height = over_side;
        std::fill_n(cursor, over_texels, 0xffcc55efu);
        {
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(cursor);
            make_placed(dev, &over_desc, &view, reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + pre_post) * 32u);
        }
        cursor += over_texels;
        for (UINT i = 0; i < pre_post; ++i, cursor += texels) {
            std::fill_n(cursor, texels, 0xff77aa00u | (0x40u + i));
            auto view = linear_view;
            view.va = reinterpret_cast<UINT64>(cursor);
            make_placed(dev, &large_desc, &view,
                        reinterpret_cast<SIZE_T>(placed_heap_mem) + (slot_start + pre_post + 1u + i) * 32u);
        }
        std::uint32_t bc7_tail_tsharp[8]{};
        EncodeGfx10TSharp2D(reinterpret_cast<std::uint64_t>(bc7_uma), 256u, 256u, 1u, 7u, 1u,
                            DXGI_FORMAT_BC7_UNORM_SRGB, xsx::d3d::kGfx10Sw64KB_S_X, false,
                            bc7_tail_tsharp, 0x5Au, 9u);
        const UINT tail_slot = slot_start + 2u * pre_post + 1u;
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + tail_slot * 32u, bc7_tail_tsharp, 32u);

        for (UINT i = 0; i < pre_post; ++i) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(slot_start + i, 0.5f, 0.5f, px.data()) ||
                px != std::array<BYTE, 4>{static_cast<BYTE>(0x10u + i), 0x88, 0x21, 0xff}) {
                std::fprintf(stderr, "[FAIL] Pre-oversized texture %u sampled (%u,%u,%u,%u)\n",
                             i, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(slot_start + pre_post, 0.75f, 0.75f, px.data()) ||
                px != std::array<BYTE, 4>{0xef, 0x55, 0xcc, 0xff}) {
                std::fprintf(stderr, "[FAIL] Oversized 16 MiB texture sampled (%u,%u,%u,%u)\n",
                             px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        for (UINT i = 0; i < pre_post; ++i) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(slot_start + pre_post + 1u + i, 0.25f, 0.75f, px.data()) ||
                px != std::array<BYTE, 4>{static_cast<BYTE>(0x40u + i), 0xaa, 0x77, 0xff}) {
                std::fprintf(stderr, "[FAIL] Post-oversized texture %u sampled (%u,%u,%u,%u)\n",
                             i, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(tail_slot, 0.5f, 0.5f, px.data()) ||
                px[0] != 255u || px[1] != 255u || px[2] != 0u || px[3] != 255u) {
                std::fprintf(stderr, "[FAIL] BC7 2x2 tail mip 7 sampled (%u,%u,%u,%u)\n",
                             px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32, 0, (2u * pre_post + 2u) * 32);
        XMemFree(mixed_uma, 0);
        xsx::d3d::XsxDetilerScratchTelemetry over_st{};
        diag->GetDetilerScratchTelemetry(&over_st);
        if (over_st.peak_live_bytes != (16ULL << 20) || over_st.peak_live_pages != 1ULL || over_st.live_bytes != 0ULL) {
            std::fprintf(stderr,
                         "[FAIL] Oversized 16 MiB scratch peak=%llu B (pages=%llu) live_after=%llu B, expected 16 MiB (1 page) and 0 B retained\n",
                         static_cast<unsigned long long>(over_st.peak_live_bytes),
                         static_cast<unsigned long long>(over_st.peak_live_pages),
                         static_cast<unsigned long long>(over_st.live_bytes));
            return false;
        }
        std::printf("[PASS] Bounded detiler scratch window preserved pre/oversized(16 MiB)/post textures (peak 16 MiB / 1 page, 0 B retained) and 2x2 BC7 tail mip\n");
    }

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

    // Regression: Bogus raw ring-heap bytes decoding as out-of-spec T# descriptors (e.g. 16 mips,
    // 1D+BC7, 1D with height_m1>0 & high max_mip, Width>16384, ArraySize>2048, unaligned BC7)
    // must be rejected cleanly before GetResourceAllocationInfo / CreatePlacedResource.
    {
        auto* dummy_uma = static_cast<BYTE*>(XMemVirtualAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, 0, PAGE_READWRITE));
        if (!dummy_uma) return false;
        std::memset(dummy_uma, 0x5A, 65536);
        const UINT64 va = reinterpret_cast<UINT64>(dummy_uma);
        const auto write_raw_tsharp = [&](UINT slot, UINT rsrc_type, UINT img_fmt, UINT w, UINT h,
                                          UINT depth_field, UINT base_arr, UINT last_lvl, UINT max_mip) {
            const UINT wm1 = w - 1u;
            const UINT hm1 = h - 1u;
            std::uint32_t words[8]{};
            words[0] = static_cast<std::uint32_t>(va >> 8);
            words[1] = static_cast<std::uint32_t>((va >> 40) & 0xFFu) | ((img_fmt & 0x1FFu) << 20) | ((wm1 & 0x3u) << 30);
            words[2] = ((wm1 >> 2) & 0x3FFFu) | ((hm1 & 0x3FFFu) << 14);
            words[3] = ((last_lvl & 0xFu) << 16) | (9u << 20) | ((rsrc_type & 0xFu) << 28);
            words[4] = (depth_field & 0x1FFFu) | ((base_arr & 0x1FFFu) << 16);
            words[5] = (max_mip & 0xFu) << 4;
            std::memcpy(static_cast<BYTE*>(placed_heap_mem) + slot * 32u, words, sizeof(words));
        };
        // 1: 1D (rsrc_type=8) + R8G8B8A8 (img_fmt=37), w=4, h=8192, max_mip=15 (16 mips!)
        write_raw_tsharp(slot_start + 0, 8u, 37u, 4u, 8192u, 0u, 0u, 15u, 15u);
        // 2: 1D (rsrc_type=8) + BC7 (img_fmt=77), w=68, h=4, max_mip=3
        write_raw_tsharp(slot_start + 1, 8u, 77u, 68u, 4u, 0u, 0u, 3u, 3u);
        // 3: 2D (rsrc_type=9) + BC7 (img_fmt=77), unaligned w=69, h=4, max_mip=0
        write_raw_tsharp(slot_start + 2, 9u, 77u, 69u, 4u, 0u, 0u, 0u, 0u);
        // 4: 2D (rsrc_type=9) + R8G8B8A8 (img_fmt=37), oversized w=40000 (>16384), h=4, max_mip=15
        write_raw_tsharp(slot_start + 3, 9u, 37u, 40000u, 4u, 0u, 0u, 15u, 15u);
        // 5: 2D_ARRAY (rsrc_type=13) + R8G8B8A8 (img_fmt=37), w=8, h=8, array>2048
        write_raw_tsharp(slot_start + 4, 13u, 37u, 8u, 8u, 5000u, 0u, 0u, 0u);
        // 6: Valid 2D 8x8 R8G8B8A8 with RDNA2 unclamped MAX_MIP=15 (clamped to 4 legal mips)
        write_raw_tsharp(slot_start + 5, 9u, 37u, 8u, 8u, 0u, 0u, 0u, 15u);

        std::array<BYTE, 4> probe_px{};
        if (!sample_slot_uv(slot_start + 5, 0.5f, 0.5f, probe_px.data())) {
            std::fprintf(stderr, "[FAIL] Valid 8x8 T# with MAX_MIP=15 failed after adversarial T# slots\n");
            return false;
        }
        std::memset(static_cast<BYTE*>(placed_heap_mem) + slot_start * 32u, 0, 6u * 32u);
        XMemFree(dummy_uma, 0);
        std::printf("[PASS] Adversarial/out-of-spec raw T# descriptors safely rejected and MAX_MIP=15 clamped\n");
    }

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

    // =======================================================================
    // Subtest 5: Verzögerte native Allokation platzierter BC-Texturen (Byte-exakt):
    //   (L1) 0 Byte Eager-Allokation + SFS-Streaming + direkte SRVs (CreateSRV / CreatePlacedSrv / T#)
    //   (L2) Erster Zugriff als Kopierquelle (CopyTextureRegion auf COPY- & DIRECT-Queue + CopyResource)
    //   (L3) Teil-Schreibzugriff (CopyTextureRegion Sub-Box + WriteToSubresource + Rebind gebundener SRVs)
    //   (L4) Sequenzielle Wiederverwendung derselben Gastadresse (inkl. GpuAuthoritative->Streamed & Innenbereich)
    //   (L5) Bestehende native Ausweichpfade (RGBA8-RT, BC+UAV, Linear 0x100, 4KB Small-Console-BC1)
    // =======================================================================
    {
        auto create_placed_x = [&](std::uint64_t va, const D3D12_RESOURCE_DESC1& d1,
                                   const D3D12_CLEAR_VALUE* cv, void** out_res) -> HRESULT {
            return Vtbl<HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t,
                                         const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0x428)(
                dev, va, &d1, 0u, cv, xsx::d3d::kIidID3D12Resource, out_res);
        };
        auto make_unique_bc7_block = [](std::uint32_t salt, std::uint32_t mip, std::uint32_t bx, std::uint32_t by,
                                        std::uint8_t out_blk[16]) {
            const std::uint32_t h = (salt * 73u) ^ (mip * 19u) ^ (bx * 7u) ^ (by * 13u);
            const std::uint8_t r8 = static_cast<std::uint8_t>(((h & 0x3Fu) << 2) | 2u);
            const std::uint8_t g8 = static_cast<std::uint8_t>((((h >> 6) & 0x3Fu) << 2) | 2u);
            const std::uint8_t b8 = static_cast<std::uint8_t>((((h >> 12) & 0x3Fu) << 2) | 2u);
            EncodeSolidBc7Mode6Block(r8, g8, b8, 255u, out_blk);
        };
        auto populate_bc7_mips = [&](const xsx::d3d::Gfx10SurfaceLayout& lay, std::uint8_t pb_xor,
                                     void* dst_uma, std::vector<std::vector<std::uint8_t>>& out_linear_mips,
                                     std::uint32_t salt) {
            std::memset(dst_uma, 0, static_cast<std::size_t>(lay.total_byte_size));
            out_linear_mips.resize(lay.total_mips);
            for (std::uint32_t m = 0u; m < lay.total_mips; ++m) {
                const auto& ml = lay.mips[m];
                auto& lin = out_linear_mips[m];
                lin.resize(std::size_t(ml.elem_width) * ml.elem_height * 16u);
                for (std::uint32_t by = 0u; by < ml.elem_height; ++by) {
                    for (std::uint32_t bx = 0u; bx < ml.elem_width; ++bx) {
                        make_unique_bc7_block(salt, m, bx, by, lin.data() + (std::size_t(by) * ml.elem_width + bx) * 16u);
                    }
                }
                xsx::d3d::SwizzleLinearToGfx10Cpu(lay, m, 0u, pb_xor, lin.data(), ml.elem_width * 16u,
                                                  dst_uma, static_cast<std::size_t>(lay.total_byte_size));
            }
        };
        auto readback_bc_mip_exact = [&](void* guest_tex, UINT subresource, const D3D12_RESOURCE_DESC& rd,
                                         std::uint32_t elem_w, std::uint32_t elem_h, std::uint32_t bpe,
                                         void* use_q, ID3D12CommandAllocator* use_ca, void* use_cl,
                                         std::vector<std::uint8_t>& out_tight) -> bool {
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            UINT nrows = 0u;
            UINT64 row_sz = 0ULL, tot_sz = 0ULL;
            nat_dev->GetCopyableFootprints(&rd, subresource, 1u, 0ULL, &fp, &nrows, &row_sz, &tot_sz);
            if (!tot_sz || tot_sz == UINT64_MAX || nrows != elem_h || row_sz != UINT64(elem_w) * bpe) return false;

            D3D12_RESOURCE_DESC rbd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, (tot_sz + 255ULL) & ~255ULL, 1u, 1u, 1u,
                                    DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
            void* tmp_rb = nullptr;
            if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                             D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                    dev, &rb_hp, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST,
                    nullptr, xsx::d3d::kIidID3D12Resource, &tmp_rb)) || !tmp_rb) {
                return false;
            }

            Vtbl<HRESULT(WINAPI*)(void*)>(use_ca, 0x40)(use_ca);
            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(use_cl, 0x458)(use_cl, use_ca, nullptr, 0u);
            D3D12_TEXTURE_COPY_LOCATION dst_l{};
            dst_l.pResource = static_cast<ID3D12Resource*>(tmp_rb);
            dst_l.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst_l.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION src_l{};
            src_l.pResource = static_cast<ID3D12Resource*>(guest_tex);
            src_l.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            src_l.SubresourceIndex = subresource;
            Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(use_cl, 0x80)(
                use_cl, &dst_l, 0u, 0u, 0u, &src_l, nullptr);
            Vtbl<HRESULT(WINAPI*)(void*)>(use_cl, 0x48)(use_cl);
            void* cls_arr[1] = {use_cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(use_q, 0x50)(use_q, 1u, cls_arr);
            if (!WaitQueueIdle(nat_dev, use_q)) {
                Vtbl<ULONG(WINAPI*)(void*)>(tmp_rb, 0x10)(tmp_rb);
                return false;
            }
            const std::uint8_t* mapped = nullptr;
            if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(tmp_rb, 0x40)(
                    tmp_rb, 0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&mapped)))) || !mapped) {
                Vtbl<ULONG(WINAPI*)(void*)>(tmp_rb, 0x10)(tmp_rb);
                return false;
            }
            out_tight.resize(std::size_t(elem_w) * elem_h * bpe);
            for (std::uint32_t r = 0u; r < elem_h; ++r) {
                std::memcpy(out_tight.data() + std::size_t(r) * elem_w * bpe,
                            mapped + fp.Offset + std::size_t(r) * fp.Footprint.RowPitch,
                            std::size_t(elem_w) * bpe);
            }
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(tmp_rb, 0x48)(tmp_rb, 0u, nullptr);
            Vtbl<ULONG(WINAPI*)(void*)>(tmp_rb, 0x10)(tmp_rb);
            return true;
        };

        // --- (L1) Zero Eager Allocation + Direct SRV (CPU->GPU Heap Copy) + 3-Stage SFS Streaming ---
        xsx::d3d::Gfx10SurfaceLayout lazy_bc7_lay{};
        xsx::d3d::ComputeGfx10SurfaceLayout(256u, 256u, 1u, 9u, false,
                                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, lazy_bc7_lay);
        xsx::d3d::Gfx10SurfaceLayout sfs_bc7_lay{};
        xsx::d3d::ComputeGfx10SurfaceLayout(512u, 512u, 1u, 10u, false,
                                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, sfs_bc7_lay);
        void* sfs_bc_ap = XMemVirtualAlloc(nullptr, 0x80000u, MEM_RESERVE, 0u, PAGE_NOACCESS);
        const auto sfs_bc_base = reinterpret_cast<std::uint64_t>(sfs_bc_ap);
        const std::uint8_t kPbL1 = 0x5Au;
        const std::uint64_t sfs_bc_va = sfs_bc_base | (static_cast<std::uint64_t>(kPbL1) << 8);

        std::uintptr_t l1_pages = static_cast<std::uintptr_t>(sfs_bc7_lay.total_byte_size / 65536ULL);
        std::vector<std::uintptr_t> l1_pfns(l1_pages, 0u);
        if (!sfs_bc_ap || sfs_bc7_lay.first_mip_in_tail != 2u || l1_pages != 6u ||
            !XMemAllocatePhysicalPages(0u, &l1_pages, l1_pfns.data())) {
            return false;
        }

        std::vector<std::uint8_t> l1_full_bytes(static_cast<std::size_t>(sfs_bc7_lay.total_byte_size), 0u);
        {
            std::uint8_t b_m0[16]{}, b_m1[16]{}, b_m2[16]{};
            EncodeSolidBc7Mode6Block(220u, 40u, 90u, 255u, b_m0);
            EncodeSolidBc7Mode6Block(40u, 210u, 90u, 255u, b_m1);
            EncodeSolidBc7Mode6Block(30u, 90u, 230u, 255u, b_m2);
            for (std::uint32_t m = 0u; m < 10u; ++m) {
                const auto& ml = sfs_bc7_lay.mips[m];
                std::vector<std::uint8_t> lin(std::size_t(ml.elem_width) * ml.elem_height * 16u);
                const std::uint8_t* pick = (m == 0u) ? b_m0 : ((m == 1u) ? b_m1 : b_m2);
                for (std::size_t k = 0u; k < std::size_t(ml.elem_width) * ml.elem_height; ++k)
                    std::memcpy(lin.data() + k * 16u, pick, 16u);
                xsx::d3d::SwizzleLinearToGfx10Cpu(sfs_bc7_lay, m, 0u, kPbL1, lin.data(), ml.elem_width * 16u,
                                                  l1_full_bytes.data(), l1_full_bytes.size());
            }
            XMemWritePhysicalPages(l1_pfns.data(), 0u, l1_full_bytes.data(), l1_full_bytes.size());
        }
        // Nur Mip-Tail-Page (+0x0, Mips 2..9) initial mappen
        void* l1_tail_va[1] = {sfs_bc_ap};
        XMemMapPhysicalPagesScatter(l1_tail_va, 1u, &l1_pfns[0]);

        D3D12_RESOURCE_DESC1 bc7_desc1{};
        bc7_desc1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        bc7_desc1.Width = 256ULL;
        bc7_desc1.Height = 256u;
        bc7_desc1.DepthOrArraySize = 1u;
        bc7_desc1.MipLevels = 9u;
        bc7_desc1.Format = DXGI_FORMAT_BC7_UNORM;
        bc7_desc1.SampleDesc = {1u, 0u};
        bc7_desc1.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | xsx::d3d::kGfx10Sw64KB_S_X);
        bc7_desc1.Flags = D3D12_RESOURCE_FLAG_NONE;

        D3D12_RESOURCE_DESC1 l1_bc7_desc1 = bc7_desc1;
        l1_bc7_desc1.Width = 512ULL;
        l1_bc7_desc1.Height = 512u;
        l1_bc7_desc1.MipLevels = 10u;

        void* l1_tex = nullptr;
        if (FAILED(create_placed_x(sfs_bc_va, l1_bc7_desc1, nullptr, &l1_tex)) || !l1_tex) {
            std::fprintf(stderr, "[FAIL] Lazy BC7 CreatePlacedResourceX failed\n");
            return false;
        }
        if (diag->UnwrapResourceNative(l1_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] Lazy BC7 allocated native ID3D12Resource eagerly\n");
            return false;
        }
        Vtbl<HRESULT(WINAPI*)(void*, LPCWSTR)>(l1_tex, 0x30)(l1_tex, L"LazyPlacedBc7_L1");
        D3D12_RESOURCE_DESC q_desc{};
        Vtbl<D3D12_RESOURCE_DESC*(WINAPI*)(void*, D3D12_RESOURCE_DESC*)>(l1_tex, 0x50)(l1_tex, &q_desc);
        D3D12_HEAP_PROPERTIES q_hp{};
        D3D12_HEAP_FLAGS q_hf = D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES;
        const auto q_va = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(l1_tex, 0x58)(l1_tex);
        const HRESULT q_hphr = Vtbl<HRESULT(WINAPI*)(void*, D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS*)>(
            l1_tex, 0x70)(l1_tex, &q_hp, &q_hf);
        if (FAILED(q_hphr) || q_hp.Type != D3D12_HEAP_TYPE_DEFAULT || q_va != sfs_bc_va ||
            q_desc.Width != 512ULL || q_desc.Height != 512u || q_desc.MipLevels != 10u ||
            q_desc.Format != DXGI_FORMAT_BC7_UNORM || diag->UnwrapResourceNative(l1_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] Lazy BC7 metadata/SetName triggered allocation or returned wrong desc\n");
            return false;
        }

        // CPU-only Staging-Heap: Dev_CreateSRV darf weder l1_tex noch UmaTextureCache sofort materialisieren!
        const UINT cpu_srv_incr = Vtbl<UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0x78)(
            dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        D3D12_DESCRIPTOR_HEAP_DESC cpu_srv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        void* cpu_srv_heap = nullptr;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**)>(dev, 0x70)(
                dev, &cpu_srv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &cpu_srv_heap)) || !cpu_srv_heap) return false;
        const std::uint64_t cpu_srv_base = Vtbl<std::uint64_t(WINAPI*)(void*)>(cpu_srv_heap, 0x48)(cpu_srv_heap);
        const std::uint64_t gpu_placed_base = reinterpret_cast<std::uint64_t>(placed_heap_mem);

        const std::uint64_t cached_before_cpu_srv = xsx::GlobalTelemetry().uma_textures_cached.load(std::memory_order_relaxed);
        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, l1_tex, nullptr, cpu_srv_base);
        // Kopiere per CopyDescriptorsSimple in Slot 20200 des Shader-Visible-Heaps (plus CreatePlacedSrv @ 20201 & T# @ 20202)
        const std::uint64_t cached_after_cpu_srv = xsx::GlobalTelemetry().uma_textures_cached.load(std::memory_order_relaxed);
        if (diag->UnwrapResourceNative(l1_tex) != nullptr || cached_after_cpu_srv != cached_before_cpu_srv) {
            std::fprintf(stderr, "[FAIL] CPU-heap Dev_CreateSRV eagerly materialized resource or UmaTextureCache\n");
            return false;
        }
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t, std::uint64_t, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
            dev, 1u, gpu_placed_base + 20200u * 32u, cpu_srv_base, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_RESOURCE_DESC bc7_rd0{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ULL, 256ULL, 256u, 1u, 9u,
                                    DXGI_FORMAT_BC7_UNORM, {1u, 0u},
                                    static_cast<D3D12_TEXTURE_LAYOUT>(0x100u | xsx::d3d::kGfx10Sw64KB_S_X),
                                    D3D12_RESOURCE_FLAG_NONE};
        D3D12_RESOURCE_DESC l1_bc7_rd0 = bc7_rd0;
        l1_bc7_rd0.Width = 512ULL;
        l1_bc7_rd0.Height = 512u;
        l1_bc7_rd0.MipLevels = 10u;
        PlacedView l1_pv{};
        l1_pv.va = sfs_bc_va;
        l1_pv.srv.Format = DXGI_FORMAT_BC7_UNORM;
        l1_pv.srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        l1_pv.srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        l1_pv.srv.Texture2D.MipLevels = 10u;
        make_placed(dev, &l1_bc7_rd0, &l1_pv, static_cast<SIZE_T>(gpu_placed_base + 20201u * 32u));
        l1_pv.srv.Texture2D.MipLevels = 9u;

        std::uint32_t l1_tsharp[8]{};
        EncodeGfx10TSharp2D(sfs_bc_base, 512u, 512u, 1u, 0u, 10u,
                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, false, l1_tsharp, kPbL1, 10u);
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20202u * 32u, l1_tsharp, 32u);

        for (UINT sl : {20200u, 20201u, 20202u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, 0.5f, 0.5f, px.data()) ||
                std::abs(int(px[0]) - 30) > 2 || std::abs(int(px[1]) - 90) > 2 || std::abs(int(px[2]) - 230) > 2) {
                std::fprintf(stderr, "[FAIL] L1 SFS tail sample @ slot %u got (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        if (diag->UnwrapResourceNative(l1_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] L1 sampling lazy BC7 allocated duplicate native resource\n");
            return false;
        }
        // Mappe jetzt zuerst Mip 1 (+0x10000) ohne SRV-Rebind -> muss Mip 1 (40,210,90) samplen!
        void* l1_m1_va[1] = {reinterpret_cast<void*>(sfs_bc_base + 0x10000ULL)};
        XMemMapPhysicalPagesScatter(l1_m1_va, 1u, &l1_pfns[1]);
        for (UINT sl : {20200u, 20201u, 20202u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, 0.5f, 0.5f, px.data()) ||
                std::abs(int(px[0]) - 40) > 2 || std::abs(int(px[1]) - 210) > 2 || std::abs(int(px[2]) - 90) > 2) {
                std::fprintf(stderr, "[FAIL] L1 SFS mip-1 upgrade @ slot %u got (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        // Mappe jetzt Mip 0 (+0x20000..+0x50000) ohne SRV-Rebind -> muss Mip 0 (220,40,90) samplen!
        void* l1_m0_vas[4] = {
            reinterpret_cast<void*>(sfs_bc_base + 0x20000ULL),
            reinterpret_cast<void*>(sfs_bc_base + 0x30000ULL),
            reinterpret_cast<void*>(sfs_bc_base + 0x40000ULL),
            reinterpret_cast<void*>(sfs_bc_base + 0x50000ULL),
        };
        XMemMapPhysicalPagesScatter(l1_m0_vas, 4u, &l1_pfns[2]);
        for (UINT sl : {20200u, 20201u, 20202u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, 0.5f, 0.5f, px.data()) ||
                std::abs(int(px[0]) - 220) > 2 || std::abs(int(px[1]) - 40) > 2 || std::abs(int(px[2]) - 90) > 2) {
                std::fprintf(stderr, "[FAIL] L1 SFS high-mip upgrade @ slot %u got (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        if (diag->UnwrapResourceNative(l1_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] L1 SFS upgrade unexpectedly materialized guest.placed_x native resource\n");
            return false;
        }
        std::printf("[PASS] L1: Placed BC7 stayed at 0 B guest.placed_x VRAM across SetName/GetDesc/CPU-SRV/3-Stage-SFS-Streaming\n");

        // --- (L2) Erster Zugriff als Kopierquelle (COPY-Queue CopyTextureRegion + CopyResource, Byte-exakt!) ---
        D3D12_COMMAND_QUEUE_DESC copy_qd{D3D12_COMMAND_LIST_TYPE_COPY, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        void* copy_q = nullptr;
        ID3D12CommandAllocator* copy_ca = nullptr;
        void* copy_cl = nullptr;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev, 0x40)(
                dev, &copy_qd, xsx::d3d::kIidID3D12CommandQueue, &copy_q)) ||
            FAILED(Vtbl<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev, 0x48)(
                dev, D3D12_COMMAND_LIST_TYPE_COPY, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&copy_ca))) ||
            FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**)>(dev, 0x60)(
                dev, 0u, D3D12_COMMAND_LIST_TYPE_COPY, copy_ca, nullptr, xsx::d3d::kIidID3D12GraphicsCommandList, &copy_cl))) {
            std::fprintf(stderr, "[FAIL] L2 COPY queue creation failed\n");
            return false;
        }
        Vtbl<HRESULT(WINAPI*)(void*)>(copy_cl, 0x48)(copy_cl);

        void* l2_uma = XMemVirtualAlloc(nullptr, static_cast<SIZE_T>(lazy_bc7_lay.total_byte_size),
                                        MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
        const std::uint8_t kPbL2 = 0x3Cu;
        const std::uint64_t l2_va = reinterpret_cast<std::uint64_t>(l2_uma) | (static_cast<std::uint64_t>(kPbL2) << 8);
        std::vector<std::vector<std::uint8_t>> l2_ref_mips;
        populate_bc7_mips(lazy_bc7_lay, kPbL2, l2_uma, l2_ref_mips, 101u);

        void* l2_tex = nullptr;
        if (FAILED(create_placed_x(l2_va, bc7_desc1, nullptr, &l2_tex)) || !l2_tex ||
            diag->UnwrapResourceNative(l2_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] L2 lazy BC7 creation failed\n");
            return false;
        }
        D3D12_RESOURCE_DESC bc7_nat_rd = bc7_rd0;
        bc7_nat_rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        // Erster Zugriff ueberhaupt: reine COPY-Queue CopyTextureRegion (keine Draws/Dispatches -> may_sample=false!)
        for (UINT m : {0u, 1u, 2u, 3u, 5u, 8u}) {
            std::vector<std::uint8_t> got;
            const auto& ml = lazy_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l2_tex, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       copy_q, copy_ca, copy_cl, got) ||
                got.size() != l2_ref_mips[m].size() ||
                std::memcmp(got.data(), l2_ref_mips[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L2 COPY-queue CopyTextureRegion mip %u byte mismatch\n", m);
                return false;
            }
        }
        // Zweite frische Textur: erster Zugriff ueberhaupt = CopyResource(dst_tex, l2_tex_b) auf reiner Kopierliste!
        void* l2_tex_b = nullptr;
        void* l2_dst_committed = nullptr;
        if (FAILED(create_placed_x(l2_va, bc7_desc1, nullptr, &l2_tex_b)) || !l2_tex_b ||
            diag->UnwrapResourceNative(l2_tex_b) != nullptr ||
            FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                         D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                dev, &def_hp, D3D12_HEAP_FLAG_NONE, &bc7_nat_rd, D3D12_RESOURCE_STATE_COMMON,
                nullptr, xsx::d3d::kIidID3D12Resource, &l2_dst_committed)) || !l2_dst_committed) {
            return false;
        }
        Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
        Vtbl<void(WINAPI*)(void*, void*, void*)>(cl, 0x88)(cl, l2_dst_committed, l2_tex_b);
        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        {
            void* cls_arr[1] = {cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cls_arr);
            if (!WaitQueueIdle(nat_dev, q)) return false;
        }
        for (UINT m = 0u; m < 9u; ++m) {
            std::vector<std::uint8_t> got;
            const auto& ml = lazy_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l2_dst_committed, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       q, alloc, cl, got) ||
                got.size() != l2_ref_mips[m].size() ||
                std::memcmp(got.data(), l2_ref_mips[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L2 CopyResource mip %u byte mismatch\n", m);
                return false;
            }
        }
        std::printf("[PASS] L2: First access as copy source (COPY-queue CopyTextureRegion + CopyResource) byte-exact across all mips\n");

        // --- (L3) Teil-Schreibzugriff (Sub-Box CopyTextureRegion + WriteToSubresource + Pre-Bound SRV Rebind) ---
        void* l3_uma = XMemVirtualAlloc(nullptr, static_cast<SIZE_T>(lazy_bc7_lay.total_byte_size),
                                        MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
        const std::uint8_t kPbL3 = 0x69u;
        const std::uint64_t l3_base = reinterpret_cast<std::uint64_t>(l3_uma);
        const std::uint64_t l3_va = l3_base | (static_cast<std::uint64_t>(kPbL3) << 8);
        std::vector<std::vector<std::uint8_t>> l3_expected_mips;
        populate_bc7_mips(lazy_bc7_lay, kPbL3, l3_uma, l3_expected_mips, 211u);

        void* l3_tex = nullptr;
        if (FAILED(create_placed_x(l3_va, bc7_desc1, nullptr, &l3_tex)) || !l3_tex ||
            diag->UnwrapResourceNative(l3_tex) != nullptr) return false;

        // Binde direkte SRV VOR dem Teil-Schreibzugriff in Slot 20205 und sample einmal (belegt UmaTextureCache-Bindung!)
        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, l3_tex, nullptr, cpu_srv_base + 1u * cpu_srv_incr);
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t, std::uint64_t, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
            dev, 1u, gpu_placed_base + 20205u * 32u, cpu_srv_base + 1u * cpu_srv_incr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        {
            std::array<BYTE, 4> pre_px{};
            if (!sample_slot_uv(20205u, 64.5f / 256.0f, 80.5f / 256.0f, pre_px.data()) ||
                diag->UnwrapResourceNative(l3_tex) != nullptr) return false;
        }

        // Schreibe per GPU CopyTextureRegion eine 64x64-Texel-Subbox [32..96, 48..112) (= Bloecke [8..24) x [12..28)) auf Mip 0!
        constexpr UINT kBoxBx0 = 8u, kBoxBy0 = 12u, kBoxBw = 16u, kBoxBh = 16u;
        D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC patch_up_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, 256ULL * kBoxBh, 1u, 1u, 1u,
                                        DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        void* patch_up = nullptr;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                         D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**)>(dev, 0xD8)(
                dev, &up_hp, D3D12_HEAP_FLAG_NONE, &patch_up_rd, D3D12_RESOURCE_STATE_GENERIC_READ,
                nullptr, xsx::d3d::kIidID3D12Resource, &patch_up)) || !patch_up) return false;

        std::uint8_t* patch_ptr = nullptr;
        Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(patch_up, 0x40)(
            patch_up, 0u, nullptr, reinterpret_cast<void**>(&patch_ptr));
        std::memset(patch_ptr, 0, 256u * kBoxBh);
        std::uint8_t patch_solid_blk[16]{};
        EncodeSolidBc7Mode6Block(14u, 242u, 188u, 255u, patch_solid_blk);
        for (UINT py = 0u; py < kBoxBh; ++py) {
            for (UINT px = 0u; px < kBoxBw; ++px) {
                std::uint8_t blk[16]{};
                if (px == 8u && py == 8u) {
                    std::memcpy(blk, patch_solid_blk, 16u);
                } else {
                    make_unique_bc7_block(999u, 0u, px, py, blk);
                }
                std::memcpy(patch_ptr + py * 256u + px * 16u, blk, 16u);
                std::memcpy(l3_expected_mips[0].data() + ((kBoxBy0 + py) * 64u + (kBoxBx0 + px)) * 16u, blk, 16u);
            }
        }
        Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(patch_up, 0x48)(patch_up, 0u, nullptr);

        Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
        Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
        {
            D3D12_TEXTURE_COPY_LOCATION dst_p{};
            dst_p.pResource = static_cast<ID3D12Resource*>(l3_tex);
            dst_p.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_p.SubresourceIndex = 0u;
            D3D12_TEXTURE_COPY_LOCATION src_p{};
            src_p.pResource = static_cast<ID3D12Resource*>(patch_up);
            src_p.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_p.PlacedFootprint.Footprint = {DXGI_FORMAT_BC7_UNORM, kBoxBw * 4u, kBoxBh * 4u, 1u, 256u};
            const D3D12_BOX src_box{0u, 0u, 0u, kBoxBw * 4u, kBoxBh * 4u, 1u};
            Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
                cl, &dst_p, kBoxBx0 * 4u, kBoxBy0 * 4u, 0u, &src_p, &src_box);
        }
        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
        {
            void* cls_arr[1] = {cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cls_arr);
            if (!WaitQueueIdle(nat_dev, q)) return false;
        }

        // Pruefe alle 9 Mips (Mip 0 inkl. 3840 unberuehrter Bloecke + 256 Patch-Bloecke, sowie Mips 1..8) BYTEGENAU!
        for (UINT m = 0u; m < 9u; ++m) {
            std::vector<std::uint8_t> got;
            const auto& ml = lazy_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l3_tex, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       q, alloc, cl, got) ||
                got.size() != l3_expected_mips[m].size() ||
                std::memcmp(got.data(), l3_expected_mips[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L3 partial CopyTextureRegion mip %u byte mismatch\n", m);
                return false;
            }
        }

        // Pruefe den BEREITS VORHER gebundenen direkten SRV @ 20205 (ohne Re-Copy!) + CreatePlacedSrv @ 20206 + T# @ 20207!
        PlacedView l3_pv = l1_pv;
        l3_pv.va = l3_va;
        make_placed(dev, &bc7_rd0, &l3_pv, static_cast<SIZE_T>(gpu_placed_base + 20206u * 32u));
        std::uint32_t l3_tsharp[8]{};
        EncodeGfx10TSharp2D(l3_base, 256u, 256u, 1u, 0u, 9u,
                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, false, l3_tsharp, kPbL3, 9u);
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20207u * 32u, l3_tsharp, 32u);

        const float patched_u = float((kBoxBx0 + 8u) * 4u + 2u) / 256.0f;
        const float patched_v = float((kBoxBy0 + 8u) * 4u + 2u) / 256.0f;
        std::uint8_t untouched_ref_blk[16]{};
        make_unique_bc7_block(211u, 0u, 2u, 2u, untouched_ref_blk);
        const std::uint32_t uh = (211u * 73u) ^ (2u * 7u) ^ (2u * 13u);
        const int exp_ur = int(((uh & 0x3Fu) << 2) | 2u);
        const int exp_ug = int((((uh >> 6) & 0x3Fu) << 2) | 2u);
        const int exp_ub = int((((uh >> 12) & 0x3Fu) << 2) | 2u);

        for (UINT sl : {20205u, 20206u, 20207u}) {
            std::array<BYTE, 4> in_px{}, out_px{};
            if (!sample_slot_uv(sl, patched_u, patched_v, in_px.data()) ||
                !sample_slot_uv(sl, 10.0f / 256.0f, 10.0f / 256.0f, out_px.data()) ||
                std::abs(int(in_px[0]) - 14) > 2 || std::abs(int(in_px[1]) - 242) > 2 || std::abs(int(in_px[2]) - 188) > 2 ||
                std::abs(int(out_px[0]) - exp_ur) > 2 || std::abs(int(out_px[1]) - exp_ug) > 2 || std::abs(int(out_px[2]) - exp_ub) > 2) {
                std::fprintf(stderr,
                             "[FAIL] L3 SRV coherence @ slot %u: in=(%u,%u,%u) out=(%u,%u,%u)\n",
                             sl, in_px[0], in_px[1], in_px[2], out_px[0], out_px[1], out_px[2]);
                return false;
            }
        }

        // Zweiter Teil-Schreibzugriff ueber Host-API WriteToSubresource auf Mip 1 Sub-Box [16..32, 16..32) (= 4x4 Bloecke)
        {
            std::vector<std::uint8_t> mip1_sub(4u * 4u * 16u);
            for (UINT py = 0u; py < 4u; ++py) {
                for (UINT px = 0u; px < 4u; ++px) {
                    std::uint8_t blk[16]{};
                    make_unique_bc7_block(777u, 1u, px, py, blk);
                    std::memcpy(mip1_sub.data() + (py * 4u + px) * 16u, blk, 16u);
                    std::memcpy(l3_expected_mips[1].data() + ((4u + py) * 32u + (4u + px)) * 16u, blk, 16u);
                }
            }
            const D3D12_BOX m1_box{16u, 16u, 0u, 32u, 32u, 1u};
            if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_BOX*, const void*, UINT, UINT)>(l3_tex, 0x60)(
                    l3_tex, 1u, &m1_box, mip1_sub.data(), 4u * 16u, 4u * 4u * 16u))) {
                std::fprintf(stderr, "[FAIL] L3 WriteToSubresource sub-box on Mip 1 failed\n");
                return false;
            }
            for (UINT m = 0u; m < 9u; ++m) {
                std::vector<std::uint8_t> got;
                const auto& ml = lazy_bc7_lay.mips[m];
                if (!readback_bc_mip_exact(l3_tex, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                           q, alloc, cl, got) ||
                    std::memcmp(got.data(), l3_expected_mips[m].data(), got.size()) != 0) {
                    std::fprintf(stderr, "[FAIL] L3 WriteToSubresource mip %u byte mismatch\n", m);
                    return false;
                }
            }
        }
        std::printf("[PASS] L3: Partial writes (CopyTextureRegion + WriteToSubresource) preserved untouched regions & mips byte-for-byte + rebound SRVs\n");

        // --- (L4) Zwei Texturen verwenden dieselbe Gastadresse nacheinander (OHNE Freigabe von l3_tex!) ---
        // l3_tex an l3_va ist aktuell GpuAuthoritative (mit aktiver nat_res in g_va_mappings & g_textures_by_va).
        // Jetzt wird l4_tex_b an DERSELBEN Adresse l3_va platziert, mit neuen UMA-Bytes!
        std::vector<std::vector<std::uint8_t>> l4_b_mips;
        populate_bc7_mips(lazy_bc7_lay, kPbL3, l3_uma, l4_b_mips, 313u);
        {
            std::uint8_t b_center[16]{};
            EncodeSolidBc7Mode6Block(248u, 180u, 24u, 255u, b_center);
            std::memcpy(l4_b_mips[0].data() + (32u * 64u + 32u) * 16u, b_center, 16u);
            xsx::d3d::SwizzleLinearToGfx10Cpu(lazy_bc7_lay, 0u, 0u, kPbL3, l4_b_mips[0].data(), 64u * 16u,
                                              l3_uma, static_cast<std::size_t>(lazy_bc7_lay.total_byte_size));
        }
        void* l4_tex_b = nullptr;
        if (FAILED(create_placed_x(l3_va, bc7_desc1, nullptr, &l4_tex_b)) || !l4_tex_b ||
            diag->UnwrapResourceNative(l4_tex_b) != nullptr) {
            std::fprintf(stderr, "[FAIL] L4 sequential texture B at reused VA allocated eagerly\n");
            return false;
        }
        // CreateSRV(l4_tex_b) @ 20208, CreatePlacedSrv(l3_va) @ 20209, roher T# @ 20210
        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, l4_tex_b, nullptr, cpu_srv_base + 2u * cpu_srv_incr);
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t, std::uint64_t, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
            dev, 1u, gpu_placed_base + 20208u * 32u, cpu_srv_base + 2u * cpu_srv_incr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        make_placed(dev, &bc7_rd0, &l3_pv, static_cast<SIZE_T>(gpu_placed_base + 20209u * 32u));
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20210u * 32u, l3_tsharp, 32u);

        const float center_uv = float(32u * 4u + 2u) / 256.0f;
        for (UINT sl : {20208u, 20209u, 20210u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, center_uv, center_uv, px.data()) ||
                std::abs(int(px[0]) - 248) > 2 || std::abs(int(px[1]) - 180) > 2 || std::abs(int(px[2]) - 24) > 2) {
                std::fprintf(stderr, "[FAIL] L4 sequential tex_B @ slot %u sampled stale tex_A: (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        // Dritte Textur l4_tex_c an l3_va: aendere NUR einen Innenblock (bx=20, by=20) ausserhalb des 160B-Spot-Checks
        // OHNE die T#-Bytes in Slot 20210 neu zu schreiben und OHNE XMemEpoch-Erhöhung!
        std::vector<std::vector<std::uint8_t>> l4_c_mips = l4_b_mips;
        {
            std::uint8_t c_interior[16]{};
            EncodeSolidBc7Mode6Block(44u, 118u, 250u, 255u, c_interior);
            std::memcpy(l4_c_mips[0].data() + (20u * 64u + 20u) * 16u, c_interior, 16u);
            xsx::d3d::SwizzleLinearToGfx10Cpu(lazy_bc7_lay, 0u, 0u, kPbL3, l4_c_mips[0].data(), 64u * 16u,
                                              l3_uma, static_cast<std::size_t>(lazy_bc7_lay.total_byte_size));
        }
        void* l4_tex_c = nullptr;
        if (FAILED(create_placed_x(l3_va, bc7_desc1, nullptr, &l4_tex_c)) || !l4_tex_c ||
            diag->UnwrapResourceNative(l4_tex_c) != nullptr) return false;

        const float interior_uv = float(20u * 4u + 2u) / 256.0f;
        {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(20210u, interior_uv, interior_uv, px.data()) ||
                std::abs(int(px[0]) - 44) > 2 || std::abs(int(px[1]) - 118) > 2 || std::abs(int(px[2]) - 250) > 2) {
                std::fprintf(stderr, "[FAIL] L4 interior-only UMA replacement missed by UmaTextureCache: (%u,%u,%u,%u)\n",
                             px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        for (UINT m = 0u; m < 9u; ++m) {
            std::vector<std::uint8_t> got;
            const auto& ml = lazy_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l4_tex_c, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       q, alloc, cl, got) ||
                std::memcmp(got.data(), l4_c_mips[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L4 sequential tex_C copy-source mip %u byte mismatch\n", m);
                return false;
            }
        }
        std::printf("[PASS] L4: Sequential guest_va reuse (GpuAuthoritative->Streamed & interior-only UMA update) byte-exact\n");

        // --- (L5) Bestehende native Ausweichpfade (BC+UAV, Linear 0x100, 4KB Small-Console-BC1) ---
        void* l5_uma = XMemVirtualAlloc(nullptr, 2u * 65536u, MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
        std::memset(l5_uma, 0, 2u * 65536u);

        // (a) BC7 mit ALLOW_UNORDERED_ACCESS -> muss sofort native ID3D12Resource anlegen!
        D3D12_RESOURCE_DESC1 bc_uav_d1 = bc7_desc1;
        bc_uav_d1.Width = 64ULL;
        bc_uav_d1.Height = 64u;
        bc_uav_d1.MipLevels = 1u;
        bc_uav_d1.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        void* l5_bc_uav = nullptr;
        if (FAILED(create_placed_x(reinterpret_cast<std::uint64_t>(l5_uma), bc_uav_d1, nullptr, &l5_bc_uav)) ||
            !l5_bc_uav || diag->UnwrapResourceNative(l5_bc_uav) == nullptr) {
            std::fprintf(stderr, "[FAIL] L5 BC+UAV fallback did not materialize native resource\n");
            return false;
        }

        // (b) Lineare 0x100 R8G8B8A8 1-Mip-Textur -> muss MakeLinearTextureSource-Pfad behalten!
        auto* lin_src = static_cast<std::uint8_t*>(l5_uma) + 0x8000u;
        for (UINT x = 0u; x < 4u; ++x) {
            const std::uint8_t c[4] = {173u, 62u, 219u, 255u};
            std::memcpy(lin_src + 256u + x * 4u, c, 4u);
        }
        D3D12_RESOURCE_DESC1 lin_d1{};
        lin_d1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        lin_d1.Width = 4ULL;
        lin_d1.Height = 2u;
        lin_d1.DepthOrArraySize = 1u;
        lin_d1.MipLevels = 1u;
        lin_d1.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        lin_d1.SampleDesc = {1u, 0u};
        lin_d1.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(0x100u);
        void* l5_lin = nullptr;
        if (FAILED(create_placed_x(reinterpret_cast<std::uint64_t>(lin_src), lin_d1, nullptr, &l5_lin)) ||
            !l5_lin || diag->UnwrapResourceNative(l5_lin) == nullptr) {
            std::fprintf(stderr, "[FAIL] L5 0x100 linear texture fallback broken\n");
            return false;
        }
        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, l5_lin, nullptr, gpu_placed_base + 20211u * 32u);
        {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(20211u, 0.5f, 0.75f, px.data()) ||
                px != std::array<BYTE, 4>{173u, 62u, 219u, 255u}) {
                std::fprintf(stderr, "[FAIL] L5 0x100 linear CreateSRV sampled (%u,%u,%u,%u)\n",
                             px[0], px[1], px[2], px[3]);
                return false;
            }
        }

        // (c) Small-Console-4KB-BC1-Array-Textur an nicht-64KiB-ausgerichteter 4KiB-Adresse (+0x17000)
        xsx::d3d::Gfx10SurfaceLayout sm_bc1_lay{};
        xsx::d3d::ComputeGfx10SurfaceLayout(4u, 4u, 4u, 1u, false,
                                            DXGI_FORMAT_BC1_UNORM, xsx::d3d::kGfx10Sw4KB_D, sm_bc1_lay);
        auto* sm_ptr = static_cast<std::uint8_t*>(l5_uma) + 0x17000u;
        std::array<std::array<std::uint8_t, 8>, 4> sm_slices{};
        for (std::uint32_t s = 0u; s < 4u; ++s) {
            for (std::size_t b = 0u; b < 8u; ++b) sm_slices[s][b] = static_cast<std::uint8_t>(0x20u + s * 31u + b * 5u);
            xsx::d3d::SwizzleLinearToGfx10Cpu(
                sm_bc1_lay, 0u, s, 0u, sm_slices[s].data(), 8u,
                sm_ptr + static_cast<std::size_t>(s * sm_bc1_lay.slice_byte_size),
                static_cast<std::size_t>(sm_bc1_lay.slice_byte_size));
        }
        D3D12_RESOURCE_DESC1 sm_d1{};
        sm_d1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        sm_d1.Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
        sm_d1.Width = 4ULL;
        sm_d1.Height = 4u;
        sm_d1.DepthOrArraySize = 4u;
        sm_d1.MipLevels = 1u;
        sm_d1.Format = DXGI_FORMAT_BC1_UNORM;
        sm_d1.SampleDesc = {1u, 0u};
        sm_d1.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        sm_d1.Flags = static_cast<D3D12_RESOURCE_FLAGS>(0x80u);
        void* l5_sm_bc1 = nullptr;
        if (FAILED(create_placed_x(reinterpret_cast<std::uint64_t>(sm_ptr), sm_d1, nullptr, &l5_sm_bc1)) ||
            !l5_sm_bc1 || diag->UnwrapResourceNative(l5_sm_bc1) != nullptr) {
            std::fprintf(stderr, "[FAIL] L5 4KB small-console BC1 did not take lazy path\n");
            return false;
        }
        D3D12_RESOURCE_DESC sm_nat_rd{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0ULL, 4ULL, 4u, 4u, 1u,
                                      DXGI_FORMAT_BC1_UNORM, {1u, 0u}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_NONE};
        for (UINT s = 0u; s < 4u; ++s) {
            std::vector<std::uint8_t> got;
            if (!readback_bc_mip_exact(l5_sm_bc1, s, sm_nat_rd, 1u, 1u, 8u, q, alloc, cl, got) ||
                got.size() != 8u || std::memcmp(got.data(), sm_slices[s].data(), 8u) != 0) {
                std::fprintf(stderr, "[FAIL] L5 4KB small-console BC1 slice %u byte mismatch\n", s);
                return false;
            }
        }
        std::printf("[PASS] L5: Native fallbacks (BC+UAV, 0x100 linear) and 4KB small-console BC1 array verified\n");

        // --- (L6) Gegenprobe: Abgewiesener Schreibzugriff darf NICHT auf GpuAuthoritative wechseln ---
        void* l6_uma = XMemVirtualAlloc(nullptr, static_cast<SIZE_T>(lazy_bc7_lay.total_byte_size),
                                        MEM_RESERVE | MEM_COMMIT, 0u, PAGE_READWRITE);
        const std::uint8_t kPbL6 = 0x45u;
        const std::uint64_t l6_base = reinterpret_cast<std::uint64_t>(l6_uma);
        const std::uint64_t l6_va = l6_base | (static_cast<std::uint64_t>(kPbL6) << 8);
        std::vector<std::vector<std::uint8_t>> l6_ref_mips;
        populate_bc7_mips(lazy_bc7_lay, kPbL6, l6_uma, l6_ref_mips, 601u);
        {
            std::uint8_t l6_c0[16]{};
            EncodeSolidBc7Mode6Block(212u, 52u, 96u, 255u, l6_c0);
            std::memcpy(l6_ref_mips[0].data() + (32u * 64u + 32u) * 16u, l6_c0, 16u);
            xsx::d3d::SwizzleLinearToGfx10Cpu(lazy_bc7_lay, 0u, 0u, kPbL6, l6_ref_mips[0].data(), 64u * 16u,
                                              l6_uma, static_cast<std::size_t>(lazy_bc7_lay.total_byte_size));
        }
        void* l6_tex = nullptr;
        if (FAILED(create_placed_x(l6_va, bc7_desc1, nullptr, &l6_tex)) || !l6_tex ||
            diag->UnwrapResourceNative(l6_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] L6 lazy BC7 creation failed\n");
            return false;
        }
        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, l6_tex, nullptr, cpu_srv_base + 3u * cpu_srv_incr);
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t, std::uint64_t, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
            dev, 1u, gpu_placed_base + 20212u * 32u, cpu_srv_base + 3u * cpu_srv_incr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        PlacedView l6_pv = l1_pv;
        l6_pv.va = l6_va;
        make_placed(dev, &bc7_rd0, &l6_pv, static_cast<SIZE_T>(gpu_placed_base + 20213u * 32u));
        std::uint32_t l6_tsharp[8]{};
        EncodeGfx10TSharp2D(l6_base, 256u, 256u, 1u, 0u, 9u,
                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, false, l6_tsharp, kPbL6, 9u);
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20214u * 32u, l6_tsharp, 32u);
        for (UINT sl : {20212u, 20213u, 20214u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, center_uv, center_uv, px.data()) ||
                std::abs(int(px[0]) - 212) > 2 || std::abs(int(px[1]) - 52) > 2 || std::abs(int(px[2]) - 96) > 2) {
                std::fprintf(stderr, "[FAIL] L6 initial SRV sample @ slot %u got (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        // Abgewiesene CPU- und GPU-Schreibversuche (unausgerichtete BC7-Box, ungueltige Subressource, nullptr, dx=2)
        {
            std::vector<std::uint8_t> dummy_blk(16u * 16u, 0xFFu);
            const D3D12_BOX bad_bc_box{2u, 0u, 0u, 18u, 16u, 1u};
            const HRESULT hr_unaligned = Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_BOX*, const void*, UINT, UINT)>(
                l6_tex, 0x60)(l6_tex, 0u, &bad_bc_box, dummy_blk.data(), 4u * 16u, 16u * 16u);
            const HRESULT hr_bad_sub = Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_BOX*, const void*, UINT, UINT)>(
                l6_tex, 0x60)(l6_tex, 9u, nullptr, dummy_blk.data(), 16u, 16u);
            const HRESULT hr_null_src = Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_BOX*, const void*, UINT, UINT)>(
                l6_tex, 0x60)(l6_tex, 0u, nullptr, nullptr, 64u * 16u, 64u * 64u * 16u);
            if (hr_unaligned != E_INVALIDARG || hr_bad_sub != E_INVALIDARG || hr_null_src != E_INVALIDARG ||
                diag->UnwrapResourceNative(l6_tex) != nullptr) {
                std::fprintf(stderr,
                             "[FAIL] L6 rejected WriteToSubresource unexpected hr=(0x%08lX,0x%08lX,0x%08lX) nat=%p\n",
                             static_cast<unsigned long>(hr_unaligned),
                             static_cast<unsigned long>(hr_bad_sub),
                             static_cast<unsigned long>(hr_null_src),
                             diag->UnwrapResourceNative(l6_tex));
                return false;
            }
            // Abgewiesenes CopyTextureRegion mit unausgerichtetem BC-Zieloffset dx=2
            Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
            D3D12_TEXTURE_COPY_LOCATION dst_bad{};
            dst_bad.pResource = static_cast<ID3D12Resource*>(l6_tex);
            dst_bad.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_bad.SubresourceIndex = 0u;
            D3D12_TEXTURE_COPY_LOCATION src_bad{};
            src_bad.pResource = static_cast<ID3D12Resource*>(patch_up);
            src_bad.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_bad.PlacedFootprint.Footprint = {DXGI_FORMAT_BC7_UNORM, 16u, 16u, 1u, 256u};
            const D3D12_BOX box_16{0u, 0u, 0u, 16u, 16u, 1u};
            Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
                cl, &dst_bad, 2u, 0u, 0u, &src_bad, &box_16);
            Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            void* cls_arr[1] = {cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cls_arr);
            if (!WaitQueueIdle(nat_dev, q) || diag->UnwrapResourceNative(l6_tex) != nullptr) {
                std::fprintf(stderr, "[FAIL] L6 rejected CopyTextureRegion materialized or broke queue\n");
                return false;
            }
        }
        // Alle urspruenglichen Bytes und unberuehrten Mips 0..8 muessen bytegenau erhalten sein
        for (UINT m = 0u; m < 9u; ++m) {
            std::vector<std::uint8_t> got;
            const auto& ml = lazy_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l6_tex, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       q, alloc, cl, got) ||
                got.size() != l6_ref_mips[m].size() ||
                std::memcmp(got.data(), l6_ref_mips[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L6 post-rejection mip %u byte mismatch\n", m);
                return false;
            }
        }
        // Auch NACH erfolgter Materialisierung darf ein abgewiesener WriteToSubresource-Aufruf NICHT GpuAuthoritative setzen
        {
            std::vector<std::uint8_t> dummy_blk(16u * 16u, 0xAAu);
            const D3D12_BOX bad_bc_box{2u, 0u, 0u, 18u, 16u, 1u};
            if (Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_BOX*, const void*, UINT, UINT)>(l6_tex, 0x60)(
                    l6_tex, 0u, &bad_bc_box, dummy_blk.data(), 4u * 16u, 16u * 16u) != E_INVALIDARG) {
                std::fprintf(stderr, "[FAIL] L6 post-materialize rejected write did not return E_INVALIDARG\n");
                return false;
            }
        }
        // Gegenprobe auf verbleibende UMA-Autoritaet: UMA-Update in l6_uma muss weiterhin in SRVs & Copy-Readback sichtbar sein!
        std::vector<std::vector<std::uint8_t>> l6_upd_mips = l6_ref_mips;
        {
            for (std::uint32_t by = 0u; by < 64u; ++by) {
                for (std::uint32_t bx = 0u; bx < 64u; ++bx) {
                    make_unique_bc7_block(602u, 0u, bx, by, l6_upd_mips[0].data() + (by * 64u + bx) * 16u);
                }
            }
            std::uint8_t l6_c1[16]{};
            EncodeSolidBc7Mode6Block(36u, 224u, 108u, 255u, l6_c1);
            std::memcpy(l6_upd_mips[0].data() + (32u * 64u + 32u) * 16u, l6_c1, 16u);
            xsx::d3d::SwizzleLinearToGfx10Cpu(lazy_bc7_lay, 0u, 0u, kPbL6, l6_upd_mips[0].data(), 64u * 16u,
                                              l6_uma, static_cast<std::size_t>(lazy_bc7_lay.total_byte_size));
        }
        for (UINT sl : {20212u, 20213u, 20214u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, center_uv, center_uv, px.data()) ||
                std::abs(int(px[0]) - 36) > 2 || std::abs(int(px[1]) - 224) > 2 || std::abs(int(px[2]) - 108) > 2) {
                std::fprintf(stderr, "[FAIL] L6 UMA authority lost after rejected write @ slot %u: (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        for (UINT m = 0u; m < 9u; ++m) {
            std::vector<std::uint8_t> got;
            const auto& ml = lazy_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l6_tex, m, bc7_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       q, alloc, cl, got) ||
                std::memcmp(got.data(), l6_upd_mips[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L6 updated UMA copy-source mip %u byte mismatch\n", m);
                return false;
            }
        }
        std::printf("[PASS] L6: Rejected writes preserved UMA authority and all 9 mips byte-for-byte\n");

        // --- (L7) Gegenprobe: Texture2DArray mit fehlender Schicht 0 und gueltigen Daten in Schicht 1 ---
        xsx::d3d::Gfx10SurfaceLayout arr_bc7_lay{};
        xsx::d3d::ComputeGfx10SurfaceLayout(256u, 256u, 2u, 9u, false,
                                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, arr_bc7_lay);
        if (!arr_bc7_lay.valid || arr_bc7_lay.array_slices != 2u ||
            arr_bc7_lay.slice_byte_size != 131072ULL || arr_bc7_lay.total_byte_size != 262144ULL) {
            std::fprintf(stderr, "[FAIL] L7 unexpected 2-slice BC7 array layout\n");
            return false;
        }
        void* l7_ap = XMemVirtualAlloc(nullptr, static_cast<SIZE_T>(arr_bc7_lay.total_byte_size),
                                       MEM_RESERVE, 0u, PAGE_NOACCESS);
        std::uintptr_t l7_pages = 2u;
        std::uintptr_t l7_pfns[2]{};
        if (!l7_ap || !XMemAllocatePhysicalPages(0u, &l7_pages, l7_pfns)) {
            std::fprintf(stderr, "[FAIL] L7 XMem reserve/alloc failed\n");
            return false;
        }
        const std::uint64_t l7_base = reinterpret_cast<std::uint64_t>(l7_ap);
        const std::uint8_t kPbL7 = 0x3Au;
        const std::uint64_t l7_va = l7_base | (static_cast<std::uint64_t>(kPbL7) << 8);
        // Mappe physische Seiten NUR fuer Schicht 1 (+0x20000, +0x30000); Schicht 0 (+0x00000..+0x1FFFF) bleibt ungemappt!
        void* l7_s1_vas[2] = {
            reinterpret_cast<void*>(l7_base + 0x20000ULL),
            reinterpret_cast<void*>(l7_base + 0x30000ULL),
        };
        if (!XMemMapPhysicalPagesScatter(l7_s1_vas, 2u, l7_pfns)) {
            std::fprintf(stderr, "[FAIL] L7 XMemMapPhysicalPagesScatter for slice 1 failed\n");
            return false;
        }
        auto* l7_s1_ptr = static_cast<std::uint8_t*>(l7_ap) + static_cast<std::size_t>(arr_bc7_lay.slice_byte_size);
        std::memset(l7_s1_ptr, 0, static_cast<std::size_t>(arr_bc7_lay.slice_byte_size));
        std::vector<std::vector<std::uint8_t>> l7_s1_expected(9u);
        for (std::uint32_t m = 0u; m < 9u; ++m) {
            const auto& ml = arr_bc7_lay.mips[m];
            auto& lin = l7_s1_expected[m];
            lin.resize(std::size_t(ml.elem_width) * ml.elem_height * 16u);
            for (std::uint32_t by = 0u; by < ml.elem_height; ++by) {
                for (std::uint32_t bx = 0u; bx < ml.elem_width; ++bx) {
                    make_unique_bc7_block(709u, m, bx, by, lin.data() + (std::size_t(by) * ml.elem_width + bx) * 16u);
                }
            }
            if (m == 0u) {
                std::uint8_t s1_orig_blk[16]{};
                EncodeSolidBc7Mode6Block(28u, 196u, 244u, 255u, s1_orig_blk);
                std::memcpy(lin.data() + (16u * 64u + 16u) * 16u, s1_orig_blk, 16u);
            }
            xsx::d3d::SwizzleLinearToGfx10Cpu(arr_bc7_lay, m, 1u, kPbL7, lin.data(), ml.elem_width * 16u,
                                              l7_s1_ptr, static_cast<std::size_t>(arr_bc7_lay.slice_byte_size));
        }

        D3D12_RESOURCE_DESC1 arr_bc7_d1 = bc7_desc1;
        arr_bc7_d1.DepthOrArraySize = 2u;
        void* l7_tex = nullptr;
        if (FAILED(create_placed_x(l7_va, arr_bc7_d1, nullptr, &l7_tex)) || !l7_tex ||
            diag->UnwrapResourceNative(l7_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] L7 lazy 2-slice BC7 array creation failed\n");
            return false;
        }

        // Baue Texture2DArray-PSO (MIMG dim=5 = 2D_ARRAY, v6 = 1.0f -> Schicht 1, PSV ResourceKind=7 = Texture2DArray)
        auto arr_isa = ps_isa;
        auto arr_samp_it = std::find(arr_isa.begin(), arr_isa.end(), EncMimg0(39u, 0xFu, 1u));
        if (arr_samp_it == arr_isa.end()) return false;
        *arr_samp_it = EncMimg0(39u, 0xFu, 5u);
        arr_isa.insert(arr_samp_it, EncVop1(1u, 6u, 242u)); // v6 = 1.0f (Slice 1)
        auto arr_bindings = ps_psv;
        arr_bindings[1].res_kind = 7u; // DXIL ResourceKind::Texture2DArray
        const auto arr_ps_dxbc = BuildFssmDxbc(ShaderStage::Pixel, 5, 0u, {pos_el}, {rt_el},
                                               arr_bindings, ps_rsrc, ps_meta, arr_isa);
        auto arr_pso_desc = gpso_desc;
        arr_pso_desc.PS = {arr_ps_dxbc.data(), arr_ps_dxbc.size()};
        void* arr_pso = nullptr;
        if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, const D3D12_GRAPHICS_PIPELINE_STATE_DESC*, REFIID, void**)>(dev, 0x50)(
                dev, &arr_pso_desc, xsx::d3d::kIidID3D12PipelineState, &arr_pso)) || !arr_pso) {
            std::fprintf(stderr, "[FAIL] L7 Texture2DArray PSO creation failed\n");
            return false;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC arr_srv{};
        arr_srv.Format = DXGI_FORMAT_BC7_UNORM;
        arr_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        arr_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        arr_srv.Texture2DArray.MostDetailedMip = 0u;
        arr_srv.Texture2DArray.MipLevels = 9u;
        arr_srv.Texture2DArray.FirstArraySlice = 0u;
        arr_srv.Texture2DArray.ArraySize = 2u;

        Vtbl<void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t)>(dev, 0x90)(
            dev, l7_tex, &arr_srv, cpu_srv_base + 4u * cpu_srv_incr);
        Vtbl<void(WINAPI*)(void*, UINT, std::uint64_t, std::uint64_t, D3D12_DESCRIPTOR_HEAP_TYPE)>(dev, 0xC0)(
            dev, 1u, gpu_placed_base + 20215u * 32u, cpu_srv_base + 4u * cpu_srv_incr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        D3D12_RESOURCE_DESC arr_bc7_rd0 = bc7_rd0;
        arr_bc7_rd0.DepthOrArraySize = 2u;
        PlacedView l7_pv{};
        l7_pv.va = l7_va;
        l7_pv.srv = arr_srv;
        make_placed(dev, &arr_bc7_rd0, &l7_pv, static_cast<SIZE_T>(gpu_placed_base + 20216u * 32u));

        std::uint32_t l7_tsharp[8]{};
        EncodeGfx10TSharp2D(l7_base, 256u, 256u, 2u, 0u, 9u,
                            DXGI_FORMAT_BC7_UNORM, xsx::d3d::kGfx10Sw64KB_S_X, false, l7_tsharp, kPbL7, 9u);
        std::memcpy(static_cast<std::uint8_t*>(placed_heap_mem) + 20217u * 32u, l7_tsharp, 32u);

        const float s1_orig_uv = float(16u * 4u + 2u) / 256.0f;
        for (UINT sl : {20215u, 20216u, 20217u}) {
            std::array<BYTE, 4> px{};
            if (!sample_slot_uv(sl, s1_orig_uv, s1_orig_uv, px.data(), arr_pso) ||
                std::abs(int(px[0]) - 28) > 2 || std::abs(int(px[1]) - 196) > 2 || std::abs(int(px[2]) - 244) > 2) {
                std::fprintf(stderr,
                             "[FAIL] L7 UmaTextureCache slice 1 SRV sample (slice 0 missing) @ slot %u got (%u,%u,%u,%u)\n",
                             sl, px[0], px[1], px[2], px[3]);
                return false;
            }
        }
        if (diag->UnwrapResourceNative(l7_tex) != nullptr) {
            std::fprintf(stderr, "[FAIL] L7 SRV sampling materialized lazy array prematurely\n");
            return false;
        }

        // Erster GPU-Zugriff als Kopierquelle: vergleiche alle 9 Mips von Schicht 1 (Subressourcen 9..17) bytegenau!
        D3D12_RESOURCE_DESC arr_nat_rd = bc7_nat_rd;
        arr_nat_rd.DepthOrArraySize = 2u;
        for (UINT m = 0u; m < 9u; ++m) {
            std::vector<std::uint8_t> got;
            const auto& ml = arr_bc7_lay.mips[m];
            if (!readback_bc_mip_exact(l7_tex, 9u + m, arr_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                       copy_q, copy_ca, copy_cl, got) ||
                got.size() != l7_s1_expected[m].size() ||
                std::memcmp(got.data(), l7_s1_expected[m].data(), got.size()) != 0) {
                std::fprintf(stderr, "[FAIL] L7 slice 1 initial copy-source mip %u byte mismatch\n", m);
                return false;
            }
        }

        // Partieller Schreibzugriff auf Schicht 1 Mip 0 (WriteToSubresource) und Mip 1 (CopyTextureRegion)
        {
            std::vector<std::uint8_t> s1_m0_patch(8u * 8u * 16u);
            std::uint8_t s1_patch_solid[16]{};
            EncodeSolidBc7Mode6Block(244u, 148u, 36u, 255u, s1_patch_solid);
            for (UINT py = 0u; py < 8u; ++py) {
                for (UINT px = 0u; px < 8u; ++px) {
                    std::uint8_t blk[16]{};
                    if (px == 4u && py == 4u) {
                        std::memcpy(blk, s1_patch_solid, 16u);
                    } else {
                        make_unique_bc7_block(881u, 0u, px, py, blk);
                    }
                    std::memcpy(s1_m0_patch.data() + (py * 8u + px) * 16u, blk, 16u);
                    std::memcpy(l7_s1_expected[0].data() + ((8u + py) * 64u + (8u + px)) * 16u, blk, 16u);
                }
            }
            const D3D12_BOX s1_m0_box{32u, 32u, 0u, 64u, 64u, 1u};
            if (FAILED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_BOX*, const void*, UINT, UINT)>(l7_tex, 0x60)(
                    l7_tex, 9u, &s1_m0_box, s1_m0_patch.data(), 8u * 16u, 8u * 8u * 16u))) {
                std::fprintf(stderr, "[FAIL] L7 WriteToSubresource on slice 1 mip 0 failed\n");
                return false;
            }

            // CopyTextureRegion Sub-Box [16..32, 16..32) (= 4x4 Bloecke) auf Schicht 1 Mip 1 (Subressource 10)
            std::uint8_t* p_up = nullptr;
            Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(patch_up, 0x40)(
                patch_up, 0u, nullptr, reinterpret_cast<void**>(&p_up));
            for (UINT py = 0u; py < 4u; ++py) {
                for (UINT px = 0u; px < 4u; ++px) {
                    std::uint8_t blk[16]{};
                    make_unique_bc7_block(883u, 1u, px, py, blk);
                    std::memcpy(p_up + py * 256u + px * 16u, blk, 16u);
                    std::memcpy(l7_s1_expected[1].data() + ((4u + py) * 32u + (4u + px)) * 16u, blk, 16u);
                }
            }
            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(patch_up, 0x48)(patch_up, 0u, nullptr);

            Vtbl<HRESULT(WINAPI*)(void*)>(alloc, 0x40)(alloc);
            Vtbl<HRESULT(WINAPI*)(void*, void*, void*, UINT)>(cl, 0x458)(cl, alloc, nullptr, 0u);
            D3D12_TEXTURE_COPY_LOCATION dst_s1m1{};
            dst_s1m1.pResource = static_cast<ID3D12Resource*>(l7_tex);
            dst_s1m1.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst_s1m1.SubresourceIndex = 10u; // Slice 1, Mip 1
            D3D12_TEXTURE_COPY_LOCATION src_s1m1{};
            src_s1m1.pResource = static_cast<ID3D12Resource*>(patch_up);
            src_s1m1.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src_s1m1.PlacedFootprint.Footprint = {DXGI_FORMAT_BC7_UNORM, 16u, 16u, 1u, 256u};
            const D3D12_BOX box_s1m1{0u, 0u, 0u, 16u, 16u, 1u};
            Vtbl<void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT,
                               const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*)>(cl, 0x80)(
                cl, &dst_s1m1, 16u, 16u, 0u, &src_s1m1, &box_s1m1);
            Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            void* cls_arr[1] = {cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, cls_arr);
            if (!WaitQueueIdle(nat_dev, q)) return false;

            const float s1_patch_uv = float(12u * 4u + 2u) / 256.0f;
            for (UINT sl : {20215u, 20216u, 20217u}) {
                std::array<BYTE, 4> p_in{}, p_orig{};
                if (!sample_slot_uv(sl, s1_patch_uv, s1_patch_uv, p_in.data(), arr_pso) ||
                    !sample_slot_uv(sl, s1_orig_uv, s1_orig_uv, p_orig.data(), arr_pso) ||
                    std::abs(int(p_in[0]) - 244) > 2 || std::abs(int(p_in[1]) - 148) > 2 || std::abs(int(p_in[2]) - 36) > 2 ||
                    std::abs(int(p_orig[0]) - 28) > 2 || std::abs(int(p_orig[1]) - 196) > 2 || std::abs(int(p_orig[2]) - 244) > 2) {
                    std::fprintf(stderr,
                                 "[FAIL] L7 rebound Texture2DArray SRV @ slot %u: patch=(%u,%u,%u) orig=(%u,%u,%u)\n",
                                 sl, p_in[0], p_in[1], p_in[2], p_orig[0], p_orig[1], p_orig[2]);
                    return false;
                }
            }
            for (UINT m = 0u; m < 9u; ++m) {
                std::vector<std::uint8_t> got;
                const auto& ml = arr_bc7_lay.mips[m];
                if (!readback_bc_mip_exact(l7_tex, 9u + m, arr_nat_rd, ml.elem_width, ml.elem_height, 16u,
                                           q, alloc, cl, got) ||
                    got.size() != l7_s1_expected[m].size() ||
                    std::memcmp(got.data(), l7_s1_expected[m].data(), got.size()) != 0) {
                    std::fprintf(stderr, "[FAIL] L7 slice 1 post-partial-write mip %u byte mismatch\n", m);
                    return false;
                }
            }
        }
        std::printf("[PASS] L7: Texture2DArray (slice 0 missing, slice 1 valid) verified across SRV, copy-source, and partial writes byte-for-byte\n");

        std::memset(static_cast<std::uint8_t*>(placed_heap_mem) + 20200u * 32u, 0, 20u * 32u);
        // Run against two isolated copies of the DLL and its real xsx.ini.
        // Distinct slice/mip colors catch both stale slice stride and excess LOD bias.
        wchar_t expected_limit[16]{};
        if (GetEnvironmentVariableW(L"XSX_TEST_TEXTURE_LIMIT", expected_limit, 16)) {
            const bool capped = std::wstring_view(expected_limit) == L"2048";
            if (!capped && std::wstring_view(expected_limit) != L"0") return false;
            constexpr unsigned width = 4096, height = 256, levels = 3, slices = 2;
            xsx::d3d::Gfx10SurfaceLayout layout{};
            constexpr auto swizzle = xsx::d3d::kGfx10Sw64KB_S_X;
            if (!xsx::d3d::ComputeGfx10SurfaceLayout(width, height, slices, levels, false,
                DXGI_FORMAT_BC7_UNORM, swizzle, layout)) return false;
            constexpr size_t page_size = 65536;
            std::uintptr_t page_count = (layout.total_byte_size + page_size - 1) / page_size;
            std::vector<std::uintptr_t> physical(page_count);
            if (!XMemAllocatePhysicalPages(0, &page_count, physical.data())) return false;
            void* source = XMemMapPhysicalPages(nullptr, page_count, physical.data());
            if (!source) return false;
            const auto addr = reinterpret_cast<UINT64>(source);
            for (unsigned s = 0; s < slices; ++s) {
                auto* destination = static_cast<BYTE*>(source) + s * layout.slice_byte_size;
                for (unsigned m = 0; m < levels; ++m) {
                    const auto& level = layout.mips[m];
                    std::array<BYTE, 16> block{};
                    EncodeSolidBc7Mode6Block(BYTE(32 + 96 * s), BYTE(32 + 64 * m), 192, 255, block.data());
                    std::vector<std::array<BYTE, 16>> blocks(size_t(level.elem_width) * level.elem_height, block);
                    xsx::d3d::SwizzleLinearToGfx10Cpu(layout, m, s, 0, blocks.data(), level.elem_width * 16,
                                                       destination, layout.slice_byte_size);
                }
            }
            for (unsigned base : {0u, 1u, 2u}) {
                constexpr UINT slot = 20218;
                UINT words[8]{};
                EncodeGfx10TSharp2D(addr, width, height, slices, base, levels - base, DXGI_FORMAT_BC7_UNORM,
                                    swizzle, false, words, 0, levels);
                auto* target = static_cast<BYTE*>(placed_heap_mem) + slot * 32;
                std::memcpy(target, words, sizeof(words));
                std::array<BYTE, 4> px{};
                const auto mip = (std::max)(base, capped ? 1u : 0u);
                if (!sample_slot_uv(slot, 0.5f, 0.5f, px.data(), arr_pso) || std::abs(int(px[0]) - 128) > 2 ||
                    std::abs(int(px[1]) - int(32 + mip * 64)) > 2 || std::abs(int(px[2]) - 192) > 2) {
                    std::fprintf(stderr, "[FAIL] material mip limit=%ls base=%u rgba=%u,%u,%u,%u\n",
                                 expected_limit, base, px[0], px[1], px[2], px[3]);
                    return false;
                }
                std::memset(target, 0, sizeof(words));
            }
            // Mip 0 of slice 1 survives while all of that slice's coarse
            // levels disappear. Slice 0 still has its entire chain.
            for (unsigned m = 1; m < levels; ++m) {
                const auto& mip = layout.mips[m];
                const auto& fine = layout.mips[0];
                if (mip.macro_block_offset % page_size || mip.mip_byte_size % page_size ||
                    (mip.macro_block_offset < fine.macro_block_offset + fine.mip_byte_size &&
                     fine.macro_block_offset < mip.macro_block_offset + mip.mip_byte_size))
                    return false;
                auto* region = static_cast<BYTE*>(source) + layout.slice_byte_size + mip.macro_block_offset;
                if (XMemMapPhysicalPages(region, mip.mip_byte_size / page_size, nullptr) != region) return false;
            }
            UINT full_view[8]{};
            EncodeGfx10TSharp2D(addr, width, height, slices, 0, levels, DXGI_FORMAT_BC7_UNORM, swizzle, false, full_view, 0, levels);
            auto* image_slot = static_cast<BYTE*>(placed_heap_mem) + 20218 * 32;
            std::memcpy(image_slot, full_view, sizeof(full_view));
            std::array<BYTE, 4> sparse_px{};
            if (!sample_slot_uv(20218, 0.5f, 0.5f, sparse_px.data(), arr_pso) ||
                std::abs(int(sparse_px[0]) - 128) > 2 || std::abs(int(sparse_px[1]) - 32) > 2) {
                std::fprintf(stderr, "[FAIL] sparse material lost its only resident mip, rgba=%u,%u,%u,%u\n",
                    sparse_px[0], sparse_px[1], sparse_px[2], sparse_px[3]);
                return false;
            }
            std::memset(image_slot, 0, sizeof(full_view));
            std::printf("[PASS] BC7 material mip limit=%ls source=0x%llx sampled slice 1, all three views, sparse fallback\n", expected_limit, addr);
            XMemFree(source, 0);
            if (!XMemFreePhysicalPages(page_count, physical.data())) return false;
        }
        Vtbl<ULONG(WINAPI*)(void*)>(arr_pso, 0x10)(arr_pso);
        Vtbl<ULONG(WINAPI*)(void*)>(l7_tex, 0x10)(l7_tex);
        Vtbl<ULONG(WINAPI*)(void*)>(l6_tex, 0x10)(l6_tex);
        XMemMapPhysicalPagesScatter(l7_s1_vas, 2u, zero_pfns);
        XMemFreePhysicalPages(2u, l7_pfns);
        XMemFree(l7_ap, 0ULL);
        XMemFree(l6_uma, 0ULL);
        void* l1_all_vas[6] = {
            sfs_bc_ap,
            l1_m1_va[0],
            l1_m0_vas[0],
            l1_m0_vas[1],
            l1_m0_vas[2],
            l1_m0_vas[3],
        };
        XMemMapPhysicalPagesScatter(l1_all_vas, 6u, zero_pfns);
        XMemFreePhysicalPages(l1_pages, l1_pfns.data());

        Vtbl<ULONG(WINAPI*)(void*)>(l5_sm_bc1, 0x10)(l5_sm_bc1);
        Vtbl<ULONG(WINAPI*)(void*)>(l5_lin, 0x10)(l5_lin);
        Vtbl<ULONG(WINAPI*)(void*)>(l5_bc_uav, 0x10)(l5_bc_uav);
        Vtbl<ULONG(WINAPI*)(void*)>(l4_tex_c, 0x10)(l4_tex_c);
        Vtbl<ULONG(WINAPI*)(void*)>(l4_tex_b, 0x10)(l4_tex_b);
        Vtbl<ULONG(WINAPI*)(void*)>(patch_up, 0x10)(patch_up);
        Vtbl<ULONG(WINAPI*)(void*)>(l3_tex, 0x10)(l3_tex);
        Vtbl<ULONG(WINAPI*)(void*)>(l2_dst_committed, 0x10)(l2_dst_committed);
        Vtbl<ULONG(WINAPI*)(void*)>(l2_tex_b, 0x10)(l2_tex_b);
        Vtbl<ULONG(WINAPI*)(void*)>(l2_tex, 0x10)(l2_tex);
        Vtbl<ULONG(WINAPI*)(void*)>(l1_tex, 0x10)(l1_tex);
        Vtbl<ULONG(WINAPI*)(void*)>(cpu_srv_heap, 0x10)(cpu_srv_heap);
        Vtbl<ULONG(WINAPI*)(void*)>(copy_cl, 0x10)(copy_cl);
        copy_ca->Release();
        Vtbl<ULONG(WINAPI*)(void*)>(copy_q, 0x10)(copy_q);
        XMemFree(l5_uma, 0ULL);
        XMemFree(l3_uma, 0ULL);
        XMemFree(l2_uma, 0ULL);
        XMemFree(sfs_bc_ap, 0ULL);
    }

    const auto& tel = xsx::GlobalTelemetry();
    const std::uint64_t uma_cached = tel.uma_textures_cached.load(std::memory_order_relaxed);
    const std::uint64_t uma_detiled = tel.uma_mips_detiled.load(std::memory_order_relaxed);
    const std::uint64_t uma_auth = tel.uma_gpu_auth_binds.load(std::memory_order_relaxed);
    const std::uint64_t uma_clamp = tel.uma_sfs_clamped_views.load(std::memory_order_relaxed);

    // Cleanup: zuerst alle D3D12-Wrapper/Heaps/Device freigeben, danach XMem-Backing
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

    XMemMapPhysicalPagesScatter(tail_va_arr, 1u, zero_pfns);
    XMemFreePhysicalPages(6u, sfs_pfns);
    XMemFree(sfs_aperture, 0ULL);
    {
        std::vector<void*> heap_vas(heap_pages);
        std::vector<std::uintptr_t> heap_zeros(heap_pages, 0u);
        for (std::size_t p = 0u; p < heap_pages; ++p) {
            heap_vas[p] = static_cast<std::uint8_t*>(placed_heap_mem) + p * 65536u;
        }
        XMemMapPhysicalPagesScatter(heap_vas.data(), heap_pages, heap_zeros.data());
        XMemFreePhysicalPages(heap_pages, heap_pfns.data());
        XMemFree(placed_heap_mem, 0ULL);
    }
    XMemFree(rt_uma, 0ULL);
    XMemFree(bc7_uma, 0ULL);
    XMemFree(linear, 0ULL);
    XMemFree(samp_mem, 0ULL);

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
