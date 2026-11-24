#include "shader_diff_oracle_tests.h"

#include "shader/dxbc_container.h"
#include "shader/rdna2_decoder.h"
#include "shader/rdna2_interpreter.h"
#include "shader/shader_recompiler.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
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

inline std::uint32_t F32Bits(float f) noexcept {
    std::uint32_t u = 0u;
    std::memcpy(&u, &f, 4u);
    return u;
}

inline float BitsF32(std::uint32_t u) noexcept {
    float f = 0.0f;
    std::memcpy(&f, &u, 4u);
    return f;
}

// --- Praezise gfx10-Instruktions-Encoder fuer differentielle Testprogramme ---
constexpr std::uint32_t EncSop1(std::uint32_t op, std::uint32_t sd, std::uint32_t s0) {
    return (0x17Du << 23) | ((sd & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSop2(std::uint32_t op, std::uint32_t sd, std::uint32_t s1, std::uint32_t s0) {
    return (0x2u << 30) | ((op & 0x7Fu) << 23) | ((sd & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSopk(std::uint32_t op, std::uint32_t sd, std::int16_t simm) {
    return (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sd & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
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
constexpr std::uint32_t EncVopc(std::uint32_t op, std::uint32_t vs1, std::uint32_t s0) {
    return (0x3Eu << 25) | ((op & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVop3A0(std::uint32_t op, std::uint32_t vd, std::uint8_t clamp = 0u,
                                  std::uint8_t opsel = 0u, std::uint8_t abs_m = 0u) {
    return (0x35u << 26) | ((op & 0x3FFu) << 16) | ((clamp & 1u) << 15) |
           ((opsel & 0xFu) << 11) | ((abs_m & 7u) << 8) | (vd & 0xFFu);
}
constexpr std::uint32_t EncVop3A1(std::uint32_t s0, std::uint32_t s1, std::uint32_t s2,
                                  std::uint8_t omod = 0u, std::uint8_t neg_m = 0u) {
    return ((static_cast<std::uint32_t>(neg_m) & 7u) << 29) |
           ((static_cast<std::uint32_t>(omod) & 3u) << 27) |
           ((s2 & 0x1FFu) << 18) | ((s1 & 0x1FFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncVop3B0(std::uint32_t op, std::uint32_t vd, std::uint32_t sdst) {
    return (0x35u << 26) | ((op & 0x3FFu) << 16) | ((sdst & 0x7Fu) << 8) | (vd & 0xFFu);
}
constexpr std::uint32_t EncVop3P0(std::uint32_t op, std::uint32_t vd, std::uint8_t opsel = 0u,
                                  std::uint8_t opsel_hi = 7u, std::uint8_t neg_hi = 0u, std::uint8_t clamp = 0u) {
    return (0x198u << 23) | ((op & 0x7Fu) << 16) | ((clamp & 1u) << 15) |
           (((opsel_hi >> 2) & 1u) << 14) | ((opsel & 7u) << 11) | ((neg_hi & 7u) << 8) | (vd & 0xFFu);
}
constexpr std::uint32_t EncVop3P1(std::uint32_t s0, std::uint32_t s1, std::uint32_t s2,
                                  std::uint8_t opsel_hi = 7u, std::uint8_t neg_lo = 0u) {
    return ((static_cast<std::uint32_t>(neg_lo) & 7u) << 29) |
           ((static_cast<std::uint32_t>(opsel_hi) & 3u) << 27) |
           ((s2 & 0x1FFu) << 18) | ((s1 & 0x1FFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncSdwaW1(std::uint8_t src0_v, std::uint8_t dst_sel, std::uint8_t dst_unused,
                                  std::uint8_t src0_sel, bool s0_sext, std::uint8_t src1_sel = 6u, bool s1_sext = false) {
    return static_cast<std::uint32_t>(src0_v) |
           ((static_cast<std::uint32_t>(dst_sel) & 7u) << 8) |
           ((static_cast<std::uint32_t>(dst_unused) & 3u) << 11) |
           ((static_cast<std::uint32_t>(src0_sel) & 7u) << 16) |
           (s0_sext ? (1u << 19) : 0u) |
           ((static_cast<std::uint32_t>(src1_sel) & 7u) << 24) |
           (s1_sext ? (1u << 27) : 0u);
}
constexpr std::uint32_t EncDpp16W1(std::uint8_t src0_v, std::uint16_t dpp_ctrl, bool bound_ctrl = true,
                                   std::uint8_t row_m = 0xFu, std::uint8_t bank_m = 0xFu) {
    return static_cast<std::uint32_t>(src0_v) |
           ((static_cast<std::uint32_t>(dpp_ctrl) & 0x1FFu) << 8) |
           (bound_ctrl ? (1u << 19) : 0u) |
           ((static_cast<std::uint32_t>(bank_m) & 0xFu) << 24) |
           ((static_cast<std::uint32_t>(row_m) & 0xFu) << 28);
}
constexpr std::uint32_t EncDpp8W1(std::uint8_t src0_v, std::uint32_t sel24) {
    return static_cast<std::uint32_t>(src0_v) | ((sel24 & 0xFFFFFFu) << 8);
}
constexpr std::uint32_t EncMubuf0(std::uint32_t op, bool offen, bool idxen, std::uint16_t off = 0u) {
    return (0x38u << 26) | ((op & 0x7Fu) << 18) | (idxen ? (1u << 13) : 0u) | (offen ? (1u << 12) : 0u) | (off & 0xFFFu);
}
constexpr std::uint32_t EncMubuf1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4 = 0u) {
    return (128u << 24) | (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}
constexpr std::uint32_t EncDs0(std::uint32_t op, std::uint16_t off = 0u) {
    return (0x36u << 26) | ((op & 0xFFu) << 18) | off;
}
constexpr std::uint32_t EncDs1(std::uint8_t addr, std::uint8_t data0, std::uint8_t vdst) {
    return (static_cast<std::uint32_t>(vdst) << 24) | (static_cast<std::uint32_t>(data0) << 8) | addr;
}
constexpr std::uint32_t EncSmem0(std::uint32_t op, std::uint8_t sdata, std::uint8_t sbase_even) {
    return (0x3Du << 26) | ((op & 0xFFu) << 18) | ((static_cast<std::uint32_t>(sdata) & 0x7Fu) << 6) |
           ((static_cast<std::uint32_t>(sbase_even) >> 1) & 0x3Fu);
}
constexpr std::uint32_t EncSmem1(std::uint8_t soffset, std::uint32_t imm21) {
    return ((static_cast<std::uint32_t>(soffset) & 0x7Fu) << 25) | (imm21 & 0x1FFFFFu);
}
constexpr std::uint32_t EncGlobal0(std::uint32_t op, std::int16_t signed_off = 0) {
    const std::uint32_t raw_off = static_cast<std::uint32_t>(static_cast<std::int32_t>(signed_off)) & 0x1FFFu;
    return (0x37u << 26) | ((op & 0x7Fu) << 18) | (2u << 14) | raw_off;
}
constexpr std::uint32_t EncGlobal1(std::uint8_t vaddr, std::uint8_t vdst) {
    return (static_cast<std::uint32_t>(vdst) << 24) | (0x7Du << 16) | vaddr;
}

std::vector<std::uint8_t> BuildComputeFspxContainer(std::uint32_t num_threads_x,
                                                    bool is_wave32,
                                                    const std::vector<std::uint32_t>& isa_words) {
    // PSV0 Chunk mit Stage=Compute (5) und NumThreads=(num_threads_x, 1, 1)
    std::vector<std::uint8_t> psv_ch;
    {
        const std::uint32_t info_sz = 0x34u;
        std::vector<std::uint8_t> psv(4u + info_sz + 4u, 0u);
        std::memcpy(psv.data(), &info_sz, 4u);
        psv[4u + 24u] = static_cast<std::uint8_t>(ShaderStage::Compute);
        const std::uint32_t ty = 1u, tz = 1u;
        std::memcpy(psv.data() + 4u + 0x24u, &num_threads_x, 4u);
        std::memcpy(psv.data() + 4u + 0x28u, &ty, 4u);
        std::memcpy(psv.data() + 4u + 0x2Cu, &tz, 4u);

        psv_ch.insert(psv_ch.end(), {'P', 'S', 'V', '0'});
        const std::uint32_t sz = static_cast<std::uint32_t>(psv.size());
        psv_ch.resize(8u);
        std::memcpy(psv_ch.data() + 4u, &sz, 4u);
        psv_ch.insert(psv_ch.end(), psv.begin(), psv.end());
    }

    // ACCC Chunk mit FSPX (Sektion 0 = RSRC2/3 fuer Wave32/Wave64, Sektion 6 = Code)
    std::vector<std::uint8_t> accc_ch;
    {
        std::vector<std::uint32_t> sec0(7u, 0u);
        sec0[4] = is_wave32 ? 0x00100000u : 0u;
        sec0[6] = (1u << 15); // 1 LDS-Block

        std::vector<std::uint32_t> payload = {
            0xD5800000u, 0x03FF0001u, 0x00000000u,
            0xD5800001u, 0x03FE0002u, 0x00000000u
        };
        payload.insert(payload.end(), isa_words.begin(), isa_words.end());

        const std::uint32_t sec0_off = 16u + 2u * 16u;
        const std::uint32_t sec0_sz = 28u;
        const std::uint32_t sec6_off = sec0_off + 32u;
        const std::uint32_t sec6_sz = static_cast<std::uint32_t>(payload.size() * 4u);
        const std::uint32_t total_sz = sec6_off + sec6_sz;

        std::vector<std::uint8_t> fspx(total_sz, 0u);
        std::memcpy(fspx.data(), "FSPX", 4u);
        const std::uint32_t ver = 1u, cnt = 2u, t0 = 0u, t6 = 6u;
        std::memcpy(fspx.data() + 4u, &ver, 4u);
        std::memcpy(fspx.data() + 8u, &cnt, 4u);
        std::memcpy(fspx.data() + 12u, &total_sz, 4u);
        std::memcpy(fspx.data() + 16u, &t0, 4u);
        std::memcpy(fspx.data() + 20u, &sec0_off, 4u);
        std::memcpy(fspx.data() + 24u, &sec0_sz, 4u);
        std::memcpy(fspx.data() + 32u, &t6, 4u);
        std::memcpy(fspx.data() + 36u, &sec6_off, 4u);
        std::memcpy(fspx.data() + 40u, &sec6_sz, 4u);
        std::memcpy(fspx.data() + sec0_off, sec0.data(), sec0_sz);
        std::memcpy(fspx.data() + sec6_off, payload.data(), sec6_sz);

        accc_ch.insert(accc_ch.end(), {'A', 'C', 'C', 'C'});
        accc_ch.resize(8u);
        std::memcpy(accc_ch.data() + 4u, &total_sz, 4u);
        accc_ch.insert(accc_ch.end(), fspx.begin(), fspx.end());
    }

    const std::uint32_t header_sz = 32u + 2u * 4u;
    std::vector<std::uint8_t> dxbc(header_sz, 0u);
    std::memcpy(dxbc.data(), "DXBC", 4u);
    const std::uint32_t one = 1u, two = 2u;
    std::memcpy(dxbc.data() + 20u, &one, 4u);
    std::memcpy(dxbc.data() + 28u, &two, 4u);

    const std::uint32_t off0 = static_cast<std::uint32_t>(dxbc.size());
    std::memcpy(dxbc.data() + 32u, &off0, 4u);
    dxbc.insert(dxbc.end(), psv_ch.begin(), psv_ch.end());

    const std::uint32_t off1 = static_cast<std::uint32_t>(dxbc.size());
    std::memcpy(dxbc.data() + 36u, &off1, 4u);
    dxbc.insert(dxbc.end(), accc_ch.begin(), accc_ch.end());

    const std::uint32_t tot = static_cast<std::uint32_t>(dxbc.size());
    std::memcpy(dxbc.data() + 24u, &tot, 4u);
    return dxbc;
}

struct GpuDiffHarness {
    void* xbox_dev = nullptr;
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    ID3D12Device* nat_dev = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    ID3D12RootSignature* rs = nullptr; // RootParam 0: SRV(t0), RootParam 1: UAV(u0)
    ID3D12Fence* fence = nullptr;
    UINT64 fence_val = 0;

    bool Init() {
        xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS p{};
        p.version = 0x20004u;
        if (FAILED(D3D12XboxCreateDevice(nullptr, &p, xsx::d3d::kIidID3D12Device11, &xbox_dev)) || !xbox_dev) {
            return false;
        }
        VtblCall<HRESULT(WINAPI*)(void*, REFIID, void**)>(xbox_dev, 0x00)(
            xbox_dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
        nat_dev = diag ? diag->GetNativeDevice() : nullptr;
        if (!nat_dev) return false;

        D3D12_ROOT_PARAMETER rps[2]{};
        rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rps[0].Descriptor = {0u, 0u};
        rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rps[1].Descriptor = {0u, 0u};
        D3D12_ROOT_SIGNATURE_DESC rsd{2u, rps, 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};

        HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        auto p_ser = reinterpret_cast<PfnSer>(GetProcAddress(h_d3d12, "D3D12SerializeRootSignature"));
        ID3DBlob* blob = nullptr;
        if (!p_ser || FAILED(p_ser(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)) || !blob) return false;
        const HRESULT hr = nat_dev->CreateRootSignature(0u, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
        blob->Release();
        if (FAILED(hr) || !rs) return false;

        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        if (FAILED(nat_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) return false;
        if (FAILED(nat_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) return false;
        if (FAILED(nat_dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr, IID_PPV_ARGS(&cl)))) return false;
        cl->Close();
        if (FAILED(nat_dev->CreateFence(0u, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return false;
        return true;
    }

    ~GpuDiffHarness() {
        if (fence) fence->Release();
        if (cl) cl->Release();
        if (alloc) alloc->Release();
        if (queue) queue->Release();
        if (rs) rs->Release();
        if (diag) diag->Release();
        if (xbox_dev) VtblCall<ULONG(WINAPI*)(void*)>(xbox_dev, 0x10)(xbox_dev);
    }

    bool RunBatchAndCompare(const char* kernel_name,
                            std::uint32_t num_threads_x,
                            bool is_wave32,
                            const std::vector<std::uint32_t>& isa_words,
                            const std::vector<std::vector<std::uint32_t>>& seed_inputs_srv,
                            std::uint32_t dwords_per_lane_out,
                            float float_abs_tol) {
        const std::size_t num_seeds = seed_inputs_srv.size();
        const std::uint32_t srv_stride = 512u;  // 256-Byte-Alignment fuer Root-SRV/UAV
        const std::uint32_t uav_stride = 1024u; // Bis zu 256 Dwords Output pro Seed

        // 1. Rekompilieren im strikten Modus (dropped_inst_count == 0, kein switch, kein WaveSize(64)!)
        const auto dxbc = BuildComputeFspxContainer(num_threads_x, is_wave32, isa_words);
        ShaderRecompiler rec;
        rec.Initialize({}, 6u);
        rec.SetStrictValidation(true);
        const auto rr = rec.Recompile(dxbc.data(), dxbc.size(), ShaderStage::Compute);
        if (!rr.success || rr.dropped_inst_count != 0u || rr.dxil_bytecode.empty()) {
            std::fprintf(stderr, "[FAIL] DiffOracle '%s' strict recompile failed: %s\n",
                         kernel_name, rr.diagnostic.c_str());
            return false;
        }
        if (rr.hlsl_source.find("switch (") != std::string::npos ||
            rr.hlsl_source.find("switch(") != std::string::npos ||
            rr.hlsl_source.find("[WaveSize(64)]") != std::string::npos) {
            std::fprintf(stderr, "[FAIL] DiffOracle '%s' emitted forbidden switch() or [WaveSize(64)]\n", kernel_name);
            return false;
        }

        // 2. Native Compute-PSO auf der RTX 4080 erzeugen
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = rs;
        cpd.CS = {rr.dxil_bytecode.data(), rr.dxil_bytecode.size()};
        ID3D12PipelineState* pso = nullptr;
        const HRESULT phr = nat_dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso));
        if (FAILED(phr) || !pso) {
            std::fprintf(stderr, "[FAIL] DiffOracle '%s' CreateComputePipelineState failed (hr=0x%08lX)\n",
                         kernel_name, static_cast<unsigned long>(phr));
            return false;
        }

        // 3. Upload-, Default-UAV- und Readback-Puffer fuer alle 100 Seeds anlegen
        const UINT64 total_srv_bytes = static_cast<UINT64>(num_seeds) * srv_stride;
        const UINT64 total_uav_bytes = static_cast<UINT64>(num_seeds) * uav_stride;
        D3D12_HEAP_PROPERTIES hp_up{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC d_srv{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, total_srv_bytes, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
                                  {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
        D3D12_RESOURCE_DESC d_uav_init = d_srv;
        d_uav_init.Width = total_uav_bytes;
        D3D12_RESOURCE_DESC d_uav = d_uav_init;
        d_uav.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ID3D12Resource* srv_up = nullptr;
        ID3D12Resource* uav_init_up = nullptr;
        ID3D12Resource* uav_def = nullptr;
        ID3D12Resource* uav_rb = nullptr;
        nat_dev->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &d_srv, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&srv_up));
        nat_dev->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &d_uav_init, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uav_init_up));
        nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &d_uav, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&uav_def));
        nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &d_uav_init, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&uav_rb));

        void* srv_ptr = nullptr;
        srv_up->Map(0u, nullptr, &srv_ptr);
        std::memset(srv_ptr, 0, static_cast<std::size_t>(total_srv_bytes));
        for (std::size_t s = 0u; s < num_seeds; ++s) {
            const auto& vec = seed_inputs_srv[s];
            std::memcpy(static_cast<std::uint8_t*>(srv_ptr) + s * srv_stride,
                        vec.data(), (std::min<std::size_t>)(vec.size() * 4u, srv_stride));
        }
        srv_up->Unmap(0u, nullptr);

        // UAV mit Sentinel 0xDEADBEEF vorfuellen (prueft Inaktiv-Lane- & Phantom-Lane-Schreibschutz!)
        void* init_ptr = nullptr;
        uav_init_up->Map(0u, nullptr, &init_ptr);
        auto* init_dw = static_cast<std::uint32_t*>(init_ptr);
        for (std::size_t i = 0u; i < total_uav_bytes / 4u; ++i) init_dw[i] = 0xDEADBEEFu;
        uav_init_up->Unmap(0u, nullptr);

        alloc->Reset();
        cl->Reset(alloc, pso);
        cl->CopyBufferRegion(uav_def, 0ULL, uav_init_up, 0ULL, total_uav_bytes);
        D3D12_RESOURCE_BARRIER b0{};
        b0.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b0.Transition = {uav_def, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        cl->ResourceBarrier(1u, &b0);

        cl->SetComputeRootSignature(rs);
        for (std::size_t s = 0u; s < num_seeds; ++s) {
            cl->SetComputeRootShaderResourceView(0u, srv_up->GetGPUVirtualAddress() + s * srv_stride);
            cl->SetComputeRootUnorderedAccessView(1u, uav_def->GetGPUVirtualAddress() + s * uav_stride);
            cl->Dispatch(1u, 1u, 1u);
        }

        D3D12_RESOURCE_BARRIER b1{};
        b1.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b1.Transition = {uav_def, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        cl->ResourceBarrier(1u, &b1);
        cl->CopyBufferRegion(uav_rb, 0ULL, uav_def, 0ULL, total_uav_bytes);
        cl->Close();

        ID3D12CommandList* lists[1] = {cl};
        queue->ExecuteCommandLists(1u, lists);
        ++fence_val;
        queue->Signal(fence, fence_val);
        if (fence->GetCompletedValue() < fence_val) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            fence->SetEventOnCompletion(fence_val, ev);
            WaitForSingleObject(ev, 10000u);
            if (ev) CloseHandle(ev);
        }

        const std::uint8_t* gpu_bytes = nullptr;
        uav_rb->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&gpu_bytes)));

        bool all_match = true;
        const std::uint32_t check_dwords = 64u * dwords_per_lane_out;
        for (std::size_t s = 0u; s < num_seeds && all_match; ++s) {
            Rdna2WaveState cpu{};
            cpu.InitializeComputeWave(is_wave32, num_threads_x, 0u);
            cpu.srv0_bytes.assign(srv_stride, 0u);
            std::memcpy(cpu.srv0_bytes.data(), seed_inputs_srv[s].data(),
                        (std::min<std::size_t>)(seed_inputs_srv[s].size() * 4u, srv_stride));
            cpu.uav0_bytes.resize(uav_stride);
            for (std::size_t k = 0u; k < uav_stride / 4u; ++k) {
                const std::uint32_t sent = 0xDEADBEEFu;
                std::memcpy(cpu.uav0_bytes.data() + k * 4u, &sent, 4u);
            }

            std::string cpu_err;
            if (!ExecuteRdna2Wave(isa_words, cpu, 200000u, &cpu_err)) {
                std::fprintf(stderr, "[FAIL] DiffOracle '%s' CPU interpreter error on seed %zu: %s\n",
                             kernel_name, s, cpu_err.c_str());
                all_match = false;
                break;
            }

            const auto* gpu_dw = reinterpret_cast<const std::uint32_t*>(gpu_bytes + s * uav_stride);
            const auto* cpu_dw = reinterpret_cast<const std::uint32_t*>(cpu.uav0_bytes.data());
            for (std::uint32_t d = 0u; d < check_dwords; ++d) {
                const std::uint32_t g = gpu_dw[d];
                const std::uint32_t c = cpu_dw[d];
                if (float_abs_tol <= 0.0f) {
                    if (g != c) {
                        std::fprintf(stderr,
                                     "[FAIL] DiffOracle '%s' seed=%zu dword=%u (lane=%u) mismatch: GPU=0x%08X CPU=0x%08X\n",
                                     kernel_name, s, d, d / dwords_per_lane_out, g, c);
                        all_match = false;
                        break;
                    }
                } else {
                    const float gf = BitsF32(g);
                    const float cf = BitsF32(c);
                    const bool both_nan = std::isnan(gf) && std::isnan(cf);
                    const bool both_inf = std::isinf(gf) && std::isinf(cf) && ((g >> 31) == (c >> 31));
                    const float diff = std::fabs(gf - cf);
                    const float scale = (std::max)(1.0f, std::fabs(cf));
                    if (!both_nan && !both_inf && !(diff <= float_abs_tol * scale)) {
                        std::fprintf(stderr,
                                     "[FAIL] DiffOracle '%s' seed=%zu dword=%u float mismatch: GPU=%g (0x%08X) CPU=%g (0x%08X)\n",
                                     kernel_name, s, d, gf, g, cf, c);
                        all_match = false;
                        break;
                    }
                }
            }
        }

        uav_rb->Unmap(0u, nullptr);
        uav_rb->Release();
        uav_def->Release();
        uav_init_up->Release();
        srv_up->Release();
        pso->Release();

        if (all_match) {
            std::printf("[PASS] DiffOracle '%s': %zu seeds x %u threads (%u dwords/seed) -> 0 mismatches\n",
                        kernel_name, num_seeds, num_threads_x, check_dwords);
        }
        return all_match;
    }
};

} // namespace

bool TestPkt17CpuVsGpuDifferentialOracle() {
    GpuDiffHarness h;
    if (!h.Init()) {
        std::fprintf(stderr, "[FAIL] DiffOracle D3D12 harness init failed\n");
        return false;
    }

    std::mt19937 rng(0xC0FFEE17u);
    constexpr std::size_t kNumSeeds = 100u;

    // Zufalls-Inputs mit gezielten IEEE-754-Sonderwerten (+0, -0, +Inf, -Inf, QNaN, Subnormal, INT_MIN)
    std::vector<std::vector<std::uint32_t>> rand_inputs(kNumSeeds, std::vector<std::uint32_t>(80u, 0u));
    for (std::size_t s = 0u; s < kNumSeeds; ++s) {
        for (std::size_t i = 0u; i < 80u; ++i) {
            rand_inputs[s][i] = rng();
        }
        rand_inputs[s][(s + 0u) & 63u] = 0x00000000u; // +0.0f
        rand_inputs[s][(s + 7u) & 63u] = 0x80000000u; // -0.0f
        rand_inputs[s][(s + 13u) & 63u] = 0x7F800000u; // +Inf
        rand_inputs[s][(s + 19u) & 63u] = 0xFF800000u; // -Inf
        rand_inputs[s][(s + 29u) & 63u] = 0x7FC01234u; // QNaN
        rand_inputs[s][(s + 37u) & 63u] = 0x80000001u; // -Denorm / INT_MIN+1
        rand_inputs[s][(s + 43u) & 63u] = F32Bits(0.25f);
        rand_inputs[s][(s + 53u) & 63u] = F32Bits(-1.5f);
    }

    bool ok = true;

    // =========================================================================
    // Kernel 1: Divergentes if/else + Skalar-/Vektor-Schleifen + Inaktiv-Lane-Schutz
    // =========================================================================
    {
        // dw 0..1:   buffer_load_dword v1, v0, s[0:3], 0 idxen
        // dw 2..3:   v_xor_b32 v2, 0xCAFE0000, v1
        // dw 4:      v_and_b32 v3, 1, v1
        // dw 5:      v_cmp_eq_u32 vcc, 1, v3
        // dw 6:      s_and_saveexec_b64 s[4:5], vcc
        // dw 7:      s_cbranch_execz +10 (-> dw 18 else_blk)
        // dw 8:      s_movk_i32 s6, 3
        // dw 9..10:  loop_a: v_add3_u32 v2, v2, v1, s6
        // dw 11..12: v_lshl_add_u32 v2, v2, 1, 7
        // dw 13:     s_addk_i32 s6, -1
        // dw 14:     s_cmpk_gt_i32 s6, 0
        // dw 15:     s_cbranch_scc1 -7 (-> dw 9)
        // dw 16:     v_and_b32 v4, 2, v1
        // dw 17:     v_cmpx_eq_u32 2, v4 (deaktiviert Haelfte der Then-Lanes; v2 muss in den anderen erhalten bleiben!)
        //   -> schieben wir noch ein v_xor_b32 fuer aktive Sub-Lanes ein:
        const std::vector<std::uint32_t> k1 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 0..1:  v1 = srv[v0*4]
            EncVop2(29u, 2u, 1u, 255u), 0xCAFE0000u,                                // 2..3:  v2 = v1 ^ 0xCAFE0000
            EncVop2(27u, 3u, 1u, 129u),                                             // 4:     v3 = v1 & 1
            EncVopc(0xC2u, 3u, 129u),                                               // 5:     v_cmp_eq_u32 vcc, 1, v3
            EncSop1(36u, 4u, 106u),                                                 // 6:     s_and_saveexec_b64 s[4:5], vcc
            EncSopp(8u, 12),                                                        // 7:     s_cbranch_execz -> dw 20
            EncSopk(0u, 6u, 3),                                                     // 8:     s6 = 3
            EncVop3A0(877u, 2u), EncVop3A1(256u + 2u, 256u + 1u, 6u),               // 9..10: loop_a: v_add3_u32 v2, v2, v1, s6
            EncVop3A0(838u, 2u), EncVop3A1(256u + 2u, 129u, 135u),                  // 11..12: v_lshl_add_u32 v2, v2, 1, 7
            EncSopk(15u, 6u, -1),                                                   // 13:    s_addk_i32 s6, -1
            EncSopk(5u, 6u, 0),                                                     // 14:    s_cmpk_gt_i32 s6, 0
            EncSopp(5u, -7),                                                        // 15:    s_cbranch_scc1 -> dw 9
            EncVop2(27u, 4u, 1u, 130u),                                             // 16:    v4 = v1 & 2
            EncVopc(0xD2u, 4u, 130u),                                               // 17:    v_cmpx_eq_u32 2, v4
            EncVop2(29u, 2u, 2u, 255u), 0x5A5A5A5Au,                                // 18..19: v2 ^= 0x5A5A5A5A (nur auf Sub-Lanes!)
            EncSop1(58u, 4u, 4u),                                                   // 20:    else_blk: s_andn2_wrexec_b64 s[4:5], s[4:5]
            EncSopp(8u, 10),                                                        // 21:    s_cbranch_execz -> dw 32
            EncVop2(22u, 5u, 1u, 132u),                                             // 22:    v5 = v1 >> 4
            EncVop2(27u, 5u, 5u, 131u),                                             // 23:    v5 = v5 & 3
            EncVopc(0xC1u, 5u, 128u),                                               // 24:    loop_b: v_cmp_lt_u32 vcc, 0, v5 (v5 > 0)
            EncSop2(15u, 126u, 106u, 126u),                                         // 25:    s_and_b64 exec, exec, vcc
            EncSopp(8u, 5),                                                         // 26:    s_cbranch_execz -> dw 32
            EncVop3A0(323u, 2u), EncVop3A1(256u + 2u, 141u, 149u),                  // 27..28: v_mad_u32_u24 v2, v2, 13, 21
            EncVop2(39u, 5u, 5u, 129u),                                             // 29:    v_subrev_nc_u32 v5, 1, v5 (v5 -= 1)
            EncSopp(2u, -7),                                                        // 30..31? wait: dw30 is 1dw! target = 30+1-7 = 24!
            // Padding s_nop damit Sprungziele dw32 exakt stimmen:
            EncSopp(0u, 0),                                                         // 31:    s_nop
            EncSop1(4u, 126u, 193u),                                                // 32:    merge: s_mov_b64 exec, -1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),                 // 33..34: buffer_store_dword v2, v0, s[0:3], 0 idxen
            EncSopp(1u, 0)                                                          // 35:    s_endpgm
        };
        ok &= h.RunBatchAndCompare("K1_DivergentControlFlowAndExec", 64u, false, k1, rand_inputs, 1u, 0.0f);
    }

    // =========================================================================
    // Kernel 2: Exakte gfx10-ALU (0*Inf=0 Legacy, OMOD/clamp, cndmask -/||,
    //           dot4c/dot4, v_fma_mix* inkl. 0xC1003E00, SDWA, perm, bfe, carry)
    // =========================================================================
    {
        const std::vector<std::uint32_t> k2 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncMubuf0(12u, false, true, 64u), EncMubuf1(0u, 2u, 0u),                // v2 = srv[lane + 16]

            // Out 0 (v10): v_mul_legacy_f32(0.0f, v1) + v_fma_legacy_f32(v1, 0.0f, 0.25f) mit mul:2 clamp -> immer 0.5f!
            EncVop2(7u, 3u, 1u, 128u),                                              // v3 = v_mul_legacy_f32(0.0f, v1) -> 0.0f selbst bei Inf/NaN!
            EncVop3A0(320u, 10u, 1u, 0u, 0u),                                       // v10 = clamp(2.0 * v_fma_legacy_f32(v1, v3, 0.5f * 0.5f))
            EncVop3A1(256u + 1u, 256u + 3u, 240u, 1u, 0u),                          // s2=240 (0.5f), omod=1 (mul:2), clamp=1 -> min(1, 2*0.5)=1.0f; testen wir div:2 (omod=3) -> 0.25f!
            // Ueberschreiben v10 mit omod=3 (div:2) + v_cndmask_b32_e64 mit -src0 / |src1|:
            EncVop3A0(320u, 4u, 1u, 0u, 0u),
            EncVop3A1(256u + 1u, 256u + 3u, 240u, 3u, 0u),                          // v4 = clamp(0.5 * fma_legacy(v1, 0.0, 0.5)) = 0.25f
            EncVop3A0(0x88u, 6u), EncVop3A1(256u + 1u, 128u | 0x3Fu, 128u),         // v_cmp_class_f32_e64 s[6:7], v1, 0x3F (NaN/-Inf/-Norm/-Denorm/-0)
            EncVop3A0(257u, 10u, 0u, 0u, 2u),                                       // v_cndmask_b32_e64 v10, -v4, |v2|, s[6:7] (abs_m=2 -> |src1|, neg_m=1 -> -src0)
            EncVop3A1(256u + 4u, 256u + 2u, 6u, 0u, 1u),

            // Out 1 (v11): v_dot4_i32_i8 + v_dot4c_i32_i8 + v_add_co_u32 + v_add_co_ci_u32
            EncVop3P0(22u, 11u, 0u, 0u), EncVop3P1(256u + 1u, 256u + 2u, 138u, 0u), // v11 = dot4_i32_i8(v1, v2, 10)
            EncVop2(13u, 11u, 1u, 256u + 2u),                                       // v11 = dot4c_i32_i8(v2, v1, v11)
            EncVop3B0(783u, 5u, 8u), EncVop3A1(256u + 1u, 255u, 128u), 0xF0000000u, // v_add_co_u32 v5, s[8:9], v1, 0xF0000000
            EncVop3B0(296u, 11u, 8u), EncVop3A1(256u + 11u, 256u + 5u, 8u),         // v_add_co_ci_u32 v11, s[8:9], v11, v5, s[8:9]

            // Out 2 (v12): v_fma_mix_f32 mit gepacktem FP16-Literalpaar 0xC1003E00 (lo=1.5h, hi=-2.5h) + mixlo/mixhi
            EncVop3P0(32u, 12u, 0x4u, 0x5u),                                        // op_sel:[0,0,1] (src2 hi=-2.5), op_sel_hi:[1,0,1] (src0 f16 lo=1.5, src1 f32, src2 f16 hi=-2.5)
            EncVop3P1(255u, 244u, 255u, 0x5u), 0xC1003E00u,                         // 1.5 * 2.0 + (-2.5) = 0.5f!
            EncVop3P0(33u, 12u, 0x0u, 0x0u), EncVop3P1(256u + 12u, 246u, 242u, 0u), // v_fma_mixlo_f16 v12, v12(0.5f), 4.0f, 1.0f -> lo = f16(3.0f)
            EncVop3P0(34u, 12u, 0x0u, 0x1u), EncVop3P1(256u + 12u, 244u, 243u, 1u), // v_fma_mixhi_f16 v12, f16lo(v12=3.0), 2.0f, -1.0f -> hi = f16(5.0f)

            // Out 3 (v13): SDWA (BYTE_1 sext + WORD_1 UNUSED_PRESERVE) + v_perm_b32 + v_bfe_i32
            EncVop1(1u, 13u, 0xF9u), EncSdwaW1(1u, 6u, 0u, 1u, true),               // v_mov_b32_sdwa v13, sext(v1[BYTE_1]) dst:DWORD PAD
            EncVop2(37u, 13u, 2u, 0xF9u), EncSdwaW1(13u, 5u, 2u, 4u, false, 0u, false), // v_add_nc_u32_sdwa v13[WORD_1 PRESERVE], v13[WORD_0], v2[BYTE_0]
            EncVop3A0(836u, 14u), EncVop3A1(256u + 1u, 256u + 2u, 255u), 0x0C090501u,   // v_perm_b32 v14, v1, v2, 0x0C090501
            EncVop3A0(329u, 15u), EncVop3A1(256u + 14u, 128u + 4u, 128u + 11u),     // v_bfe_i32 v15, v14, 4, 11
            EncVop2(29u, 13u, 15u, 256u + 13u),                                     // v13 ^= v15

            // 4 Dwords pro Lane speichern (v0 << 4)
            EncVop2(26u, 20u, 0u, 132u),                                            // v20 = v0 << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(20u, 10u, 0u),               // buffer_store_dwordx4 v[10:13], v20
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("K2_Gfx10ExactAluMixSdwaCarry", 64u, false, k2, rand_inputs, 4u, 0.0f);
    }

    // =========================================================================
    // Kernel 3: gfx10 2*pi-Trigonometrie (v_sin_f32 / v_cos_f32) & Transzendente
    // =========================================================================
    {
        std::vector<std::vector<std::uint32_t>> trig_in(kNumSeeds, std::vector<std::uint32_t>(64u, 0u));
        std::uniform_real_distribution<float> dist(-3.5f, 3.5f);
        for (std::size_t s = 0u; s < kNumSeeds; ++s) {
            for (std::size_t l = 0u; l < 64u; ++l) trig_in[s][l] = F32Bits(dist(rng));
            trig_in[s][0] = F32Bits(0.0f);
            trig_in[s][1] = F32Bits(0.125f); // sin(pi/4) = 0.70710678
            trig_in[s][2] = F32Bits(0.25f);  // sin(pi/2) = 1.0, cos(pi/2) = 0.0 (ohne 2*pi waere sin(0.25)=0.2474!)
            trig_in[s][3] = F32Bits(0.50f);  // cos(pi) = -1.0
            trig_in[s][4] = F32Bits(0.75f);  // sin(3*pi/2) = -1.0
            trig_in[s][5] = F32Bits(-0.25f); // sin(-pi/2) = -1.0
        }
        const std::vector<std::uint32_t> k3 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = angle_turns
            EncVop1(53u, 4u, 256u + 1u),                                            // v4 = v_sin_f32(v1)
            EncVop1(54u, 5u, 256u + 1u),                                            // v5 = v_cos_f32(v1)
            EncVop3A0(3u + 256u, 2u, 0u, 0u, 1u), EncVop3A1(256u + 1u, 242u, 128u), // v2 = |v1| + 1.0f (>= 1.0f fuer log/rsq/rcp)
            EncVop1(39u, 6u, 256u + 2u),                                            // v6 = v_log_f32(v2)
            EncVop1(46u, 7u, 256u + 2u),                                            // v7 = v_rsq_f32(v2)
            EncVop2(26u, 8u, 0u, 132u),                                             // v8 = v0 << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(8u, 4u, 0u),                 // store v[4:7]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("K3_TurnSinCosAndTranscendentals", 64u, false, k3, trig_in, 4u, 2e-3f);
    }

    // =========================================================================
    // Kernel 4: Wave64-auf-RTX4080-Wave32 Klasse-C Bruecke ([WaveSize(32)]):
    //           64-Lane Ballot + mbcnt_lo/hi + s_bcnt1_b64 + s_ff1_b64 +
    //           DPP8 -> DPP16(row_mirror) -> permlanex16 -> readlane(32)/writelane(45) +
    //           unbarrierter 64-Lane LDS Cross-Half Tausch (Lane l <-> Lane 63-l)!
    // =========================================================================
    {
        const std::uint32_t dpp8_swap_pairs =
            (1u << 0) | (0u << 3) | (3u << 6) | (2u << 9) | (5u << 12) | (4u << 15) | (7u << 18) | (6u << 21);
        const std::vector<std::uint32_t> k4 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            // 1. 64-Lane Ballot + Prefix-Popcount (Stream-Compaction-Muster)
            EncVop2(27u, 2u, 1u, 131u),                                             // v2 = v1 & 3
            EncVopc(0xC1u, 2u, 128u),                                               // v_cmp_lt_u32 vcc, 0, v2 (v2 > 0)
            EncSop1(16u, 6u, 106u),                                                 // s_bcnt1_i32_b64 s6, vcc
            EncSop1(20u, 7u, 106u),                                                 // s_ff1_i32_b64 s7, vcc
            EncVop3A0(869u, 10u), EncVop3A1(106u, 6u, 128u),                        // v_mbcnt_lo_u32_b32 v10, vcc_lo, s6
            EncVop3A0(870u, 10u), EncVop3A1(107u, 256u + 10u, 128u),                // v_mbcnt_hi_u32_b32 v10, vcc_hi, v10
            EncVop2(37u, 10u, 10u, 7u),                                             // v10 += s7

            // 2. 64-Lane Sub-Warp + Cross-Half Reduktion & Writelane in obere Haelfte (Lane 45)
            EncVop2(27u, 3u, 1u, 255u), 0x0000FFFFu,                                // v3 = v1 & 0xFFFF
            EncVop2(37u, 4u, 3u, 0xE9u), EncDpp8W1(3u, dpp8_swap_pairs),            // v4 = v3 + dpp8_pair_swap(v3)
            EncVop2(37u, 4u, 4u, 0xFAu), EncDpp16W1(4u, 0x140u, true),              // v4 = v4 + dpp16_row_mirror(v4)
            EncVop3A0(888u, 5u), EncVop3A1(256u + 4u, 128u, 128u),                  // v5 = v_permlanex16_b32(v4, 0, 0)
            EncVop2(37u, 4u, 5u, 256u + 4u),                                        // v4 += v5
            EncVop3A0(864u, 8u), EncVop3A1(256u + 4u, 128u + 32u, 128u),            // v_readlane_b32 s8, v4, 32 (aus oberem Warp!)
            EncVop3A0(864u, 9u), EncVop3A1(256u + 4u, 128u + 0u, 128u),             // v_readlane_b32 s9, v4, 0  (aus unterem Warp!)
            EncSop2(0u, 8u, 9u, 8u),                                                // s8 = s8 + s9
            EncVop1(1u, 11u, 256u + 4u),                                            // v11 = v4
            EncVop3A0(865u, 11u), EncVop3A1(8u, 128u + 45u, 128u),                  // v_writelane_b32 v11, s8, 45

            // 3. Unbarrierter 64-Lane LDS-Austausch zwischen Lane l und Lane (63 - l) OHNE s_barrier!
            EncVop2(26u, 6u, 0u, 130u),                                             // v6 = v0 * 4
            EncDs0(13u, 0u), EncDs1(6u, 1u, 0u),                                    // ds_write_b32 [v6], v1
            EncVop2(38u, 7u, 0u, 128u + 63u),                                       // v7 = 63 - v0
            EncVop2(26u, 7u, 7u, 130u),                                             // v7 = (63 - v0) * 4
            EncDs0(54u, 0u), EncDs1(7u, 0u, 12u),                                   // ds_read_b32 v12, [v7] (muss v1 von Lane 63-l lesen!)
            EncVop1(1u, 13u, 8u),                                                   // v13 = s8

            EncVop2(26u, 20u, 0u, 132u),                                            // v20 = v0 << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(20u, 10u, 0u),               // store v[10:13]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("K4_Wave64DualWarpBridgeAndUnbarrieredLds", 64u, false, k4, rand_inputs, 4u, 0.0f);
    }

    // =========================================================================
    // Kernel 5: s_getpc_b64 Inline-Konstantenpool (SMEM + global_load_dword/ushort)
    //           UND Phantom-Lane-Schutz bei ungerader Gruppenbreite numthreads(48,1,1)!
    // =========================================================================
    {
        // PC-Layout genau berechnen:
        // dw 0..1:  buffer_load_dword v1, v0, s[0:3], 0 idxen           (2 dw, pc=0)
        // dw 2:     s_getpc_b64 s[8:9]                                  (1 dw, pc=2 -> s8 = (2+1)*4 = 12!)
        // dw 3..4:  s_add_u32 s8, s8, 60 (Pool startet bei dw 18 -> 18*4 = 72 = 12 + 60!)
        // dw 5..6:  s_load_dwordx4 s[12:15], s[8:9], 0x0                (2 dw, pc=5)
        // dw 7:     v_and_b32 v2, 3, v0                                 (1 dw, pc=7)
        // dw 8:     v_lshlrev_b32 v3, 2, v2                             (1 dw, pc=8)
        // dw 9:     v_add_nc_u32 v3, s8, v3                             (1 dw, pc=9)
        // dw 10:    v_mov_b32 v4, s9                                    (1 dw, pc=10)
        // dw 11..12: global_load_dword v5, v[3:4], off                  (2 dw, pc=11)
        // dw 13..14: global_load_ushort v6, v[3:4], off offset:2        (2 dw, pc=13)
        // dw 15..16: v_cmp_eq_u32_e64 s[10:11], v0, v0 (alle 48 aktiven Lanes = 1; Lanes 48..63 MUESSEN 0 sein!)
        // dw 17:    s_bcnt1_i32_b64 s16, s[10:11]                       (muss 48 ergeben, NICHT 64!)
        // dw 18..19: v_readlane_b32 s17, v1, 32                         (erzwingt Klasse C!)
        // dw 20..21: v_add3_u32 v7, v5, v6, s16
        // dw 22:    v_add_nc_u32 v7, s12, v7
        // dw 23:    v_add_nc_u32 v7, s17, v7
        // dw 24..25: buffer_store_dword v7, v0, s[0:3], 0 idxen         (Lanes 48..63 bleiben auf 0xDEADBEEF!)
        // dw 26:    s_endpgm                                            (Ende bei dw 27 -> Pool ab dw 28 = 112 B, also 112 - 12 = 100!)
        const std::vector<std::uint32_t> k5 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 0..1
            EncSop1(31u, 8u, 0u),                                                   // 2:     s_getpc_b64 s[8:9] -> s8 = 12
            EncSop2(0u, 8u, 255u, 8u), 100u,                                        // 3..4:  s_add_u32 s8, s8, 100 -> 112 (dw 28)
            EncSmem0(2u, 12u, 8u), EncSmem1(0x7Du, 0u),                             // 5..6:  s_load_dwordx4 s[12:15], s[8:9], 0x0
            EncVop2(27u, 2u, 0u, 131u),                                             // 7:     v2 = v0 & 3
            EncVop2(26u, 3u, 2u, 130u),                                             // 8:     v3 = v2 << 2
            EncVop2(37u, 3u, 3u, 8u),                                               // 9:     v3 = s8 + v3
            EncVop1(1u, 4u, 9u),                                                    // 10:    v4 = s9
            EncGlobal0(12u, 0), EncGlobal1(3u, 5u),                                 // 11..12: global_load_dword v5, v[3:4], off
            EncGlobal0(10u, 2), EncGlobal1(3u, 6u),                                 // 13..14: global_load_ushort v6, v[3:4], off offset:2
            EncVop3A0(0xC2u, 10u), EncVop3A1(256u + 0u, 256u + 0u, 128u),           // 15..16: v_cmp_eq_u32_e64 s[10:11], v0, v0
            EncSop1(16u, 16u, 10u),                                                 // 17:    s_bcnt1_i32_b64 s16, s[10:11] (== 48!)
            EncVop3A0(864u, 17u), EncVop3A1(256u + 1u, 128u + 32u, 128u),           // 18..19: v_readlane_b32 s17, v1, 32
            EncVop3A0(877u, 7u), EncVop3A1(256u + 5u, 256u + 6u, 16u),              // 20..21: v_add3_u32 v7, v5, v6, s16
            EncVop2(37u, 7u, 7u, 12u),                                              // 22:    v7 += s12
            EncVop2(37u, 7u, 7u, 17u),                                              // 23:    v7 += s17
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 7u, 0u),                 // 24..25: store v7 -> uav[v0*4]
            EncSopp(1u, 0),                                                         // 26:    s_endpgm
            0xBF810000u,                                                            // 27:    Padding-s_endpgm
            // dw 28..31 (Byte 112..127): Inline-Konstantenpool!
            0x11223344u, 0x55667788u, 0x99AABBCCu, 0xDDEEFF00u,
            0xBF810000u
        };
        ok &= h.RunBatchAndCompare("K5_GetPcConstPoolAndPhantomLane48", 48u, false, k5, rand_inputs, 1u, 0.0f);
    }

    return ok;
}

} // namespace xsx::shader
