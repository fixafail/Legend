#include "shader_diff_oracle_tests.h"
#include "test_root_signature.h"

#include "shader/dxbc_container.h"
#include "shader/dxc_compiler.h"
#include "shader/hlsl_emitter.h"
#include "shader/native_compute_optimizer.h"
#include "shader/rdna2_decoder.h"
#include "shader/rdna2_interpreter.h"
#include "shader/shader_recompiler.h"
#include "shader/wave64_classifier.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>
#include <wrl/client.h>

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
constexpr std::uint32_t EncGlobal0(std::uint32_t op, std::int16_t signed_off = 0, bool glc = false) {
    const std::uint32_t raw_off = static_cast<std::uint32_t>(static_cast<std::int32_t>(signed_off)) & 0x1FFFu;
    return (0x37u << 26) | ((op & 0x7Fu) << 18) | (glc ? (1u << 16) : 0u) | (2u << 14) | raw_off;
}
constexpr std::uint32_t EncGlobal1(std::uint8_t vaddr, std::uint8_t vdst, std::uint8_t data0 = 0u) {
    return (static_cast<std::uint32_t>(vdst) << 24) | (0x7Du << 16) |
           (static_cast<std::uint32_t>(data0) << 8) | vaddr;
}
constexpr std::uint32_t EncMimg0(std::uint32_t op, std::uint8_t dmask, std::uint8_t dim = 1u,
                                 std::uint8_t nsa = 0u, bool r128 = false) {
    return (0x3Cu << 26) | ((op & 0x7Fu) << 18) | ((op >> 7) & 1u) |
           (r128 ? (1u << 15) : 0u) | ((static_cast<std::uint32_t>(dmask) & 0xFu) << 8) |
           ((static_cast<std::uint32_t>(dim) & 7u) << 3) | ((static_cast<std::uint32_t>(nsa) & 3u) << 1);
}
constexpr std::uint32_t EncMimg1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4, std::uint8_t ssamp_div4 = 0u) {
    return (static_cast<std::uint32_t>(ssamp_div4 & 0x1Fu) << 21) |
           (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}

struct OracleDispatch {
    std::uint32_t threads_y = 1, threads_z = 1;
    D3D12_DISPATCH_ARGUMENTS groups{1, 1, 1};
    bool indirect = false;
    bool serial_wave64 = false;
    // COMPUTE_PGM_RSRC2.LDS_SIZE in 512-byte blocks. The CPU reference gets exactly this LDS size,
    // so out-of-range LDS accesses behave alike on both sides.
    std::uint32_t lds_blocks = 1;
};

bool TestSerialWaveEligibility() {
    // Only CPU classification is exercised for excluded programs.
    ParsedShaderContainer container{};
    container.stage = ShaderStage::Compute;
    container.num_threads[0] = 128;
    container.num_threads[1] = container.num_threads[2] = 1;
    auto selects = [&](const std::vector<std::uint32_t>& extra) {
        std::vector<std::uint32_t> code{EncVop3A0(864,8), EncVop3A1(256,160,128)};
        code.insert(code.end(), extra.begin(), extra.end());
        code.push_back(EncSopp(1,0));
        const auto isa = DecodeRdna2Program(code, container.is_wave32);
        const auto ssa = BuildSsaProgram(container.stage, isa);
        return ClassifyWave64Dependency(container, ssa).serial_independent_waves;
    };
    if (!selects({}) || selects({EncSopp(10,0)}) || selects({EncDs0(61),EncDs1(0,0,1)}) ||
        selects({EncVop1(1,3,254)}) || selects({EncMubuf0(12,false,true) | (1u<<16), EncMubuf1(0,1)}) ||
        selects({EncMubuf0(12,false,true) | (1u<<14), EncMubuf1(0,1)}) ||
        selects({EncMubuf0(50,false,true), EncMubuf1(0,1)}) ||
        selects({EncGlobal0(20), EncGlobal1(0,1)})) return false;
    container.resources.emplace_back().res_flags = 1;
    if (selects({})) return false;
    container.resources[0].res_flags = 0;
    container.resources[0].res_type = static_cast<std::uint32_t>(PsvResourceType::UavStructuredWithCounter);
    if (selects({})) return false;
    container.resources.clear();
    container.root_abi.lds_byte_size = 512;
    if (selects({})) return false;
    container.root_abi.lds_byte_size = 0;
    container.is_wave32 = true;
    if (selects({})) return false;
    container.is_wave32 = false;
    container.num_threads[0] = 64;
    return !selects({});
}

std::vector<std::uint8_t> BuildComputeFspxContainer(std::uint32_t num_threads_x,
                                                    bool is_wave32,
                                                    const std::vector<std::uint32_t>& isa_words,
                                                    const OracleDispatch& dispatch = {}) {
    // PSV0 preserves the original console threadgroup dimensions.
    std::vector<std::uint8_t> psv_ch;
    {
        const std::uint32_t info_sz = 0x34u;
        std::vector<std::uint8_t> psv(4u + info_sz + 4u, 0u);
        std::memcpy(psv.data(), &info_sz, 4u);
        psv[4u + 24u] = static_cast<std::uint8_t>(ShaderStage::Compute);
        std::memcpy(psv.data() + 4u + 0x24u, &num_threads_x, 4u);
        std::memcpy(psv.data() + 4u + 0x28u, &dispatch.threads_y, 4u);
        std::memcpy(psv.data() + 4u + 0x2Cu, &dispatch.threads_z, 4u);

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
        sec0[6] = dispatch.serial_wave64 ? 0u : ((dispatch.lds_blocks & 0x1FFu) << 15);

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

        using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
        auto p_ser = reinterpret_cast<PfnSer>(reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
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

    enum class NativeCompute { Default, BeforePasses, AfterPasses };

    bool RunBatchAndCompare(const char* kernel_name,
                            std::uint32_t num_threads_x,
                            bool is_wave32,
                            const std::vector<std::uint32_t>& isa_words,
                            const std::vector<std::vector<std::uint32_t>>& seed_inputs_srv,
                            std::uint32_t dwords_per_lane_out,
                            float float_abs_tol, NativeCompute mode = NativeCompute::Default,
                            const OracleDispatch& dispatch = {}) {
        const std::size_t num_seeds = seed_inputs_srv.size();
        const std::uint32_t srv_stride = 512u;  // 256-Byte-Alignment fuer Root-SRV/UAV
        const auto& groups = dispatch.groups;
        const auto group_size = num_threads_x * dispatch.threads_y * dispatch.threads_z;
        const auto invocations = group_size * groups.ThreadGroupCountX * groups.ThreadGroupCountY * groups.ThreadGroupCountZ;
        const auto check_dwords = (std::max)(64u, invocations + (dispatch.serial_wave64 ? 64u : 0u)) * dwords_per_lane_out;
        const auto uav_stride = (std::max)(1024u, (check_dwords * 4u + 255u) & ~255u);

        // 1. Rekompilieren im strikten Modus (dropped_inst_count == 0, kein switch, kein WaveSize(64)!)
        const auto dxbc = BuildComputeFspxContainer(num_threads_x, is_wave32, isa_words, dispatch);
        ShaderRecompiler rec;
        rec.Initialize({}, 6u);
        rec.SetStrictValidation(true);
        const auto rr = rec.Recompile(dxbc.data(), dxbc.size(), ShaderStage::Compute);
        if (!rr.success || rr.dropped_inst_count != 0u || rr.dxil_bytecode.empty()) {
            std::fprintf(stderr, "[FAIL] DiffOracle '%s' strict recompile failed: %s\n",
                         kernel_name, rr.diagnostic.c_str());
            return false;
        }
        // Diagnosis: XSX_ORACLE_DUMP_HLSL=<kernel name> writes the translated HLSL to <kernel name>.hlsl (cwd).
        if (char dump_name[128]{}; GetEnvironmentVariableA("XSX_ORACLE_DUMP_HLSL", dump_name, sizeof(dump_name)) > 0u &&
                                   std::strcmp(dump_name, kernel_name) == 0) {
            if (FILE* f = std::fopen((std::string(kernel_name) + ".hlsl").c_str(), "wb")) {
                std::fwrite(rr.hlsl_source.data(), 1u, rr.hlsl_source.size(), f);
                std::fclose(f);
            }
        }
        if (rr.hlsl_source.find("switch (") != std::string::npos ||
            rr.hlsl_source.find("switch(") != std::string::npos ||
            rr.hlsl_source.find("[WaveSize(64)]") != std::string::npos) {
            std::fprintf(stderr, "[FAIL] DiffOracle '%s' emitted forbidden switch() or [WaveSize(64)]\n", kernel_name);
            return false;
        }

        if (dispatch.serial_wave64 &&
            (rr.hlsl_source.find("void _xsx_compute_wave(") == std::string::npos ||
             rr.hlsl_source.find("[numthreads(64, 1, 1)]") == std::string::npos)) {
            std::fprintf(stderr, "[FAIL] DiffOracle '%s' did not emit one physical wave64 group\n", kernel_name);
            return false;
        }
        Microsoft::WRL::ComPtr<ID3D12CommandSignature> indirect;
        if (dispatch.indirect) {
            D3D12_INDIRECT_ARGUMENT_DESC arg{};
            arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            D3D12_COMMAND_SIGNATURE_DESC signature{};
            signature.ByteStride = sizeof(groups);
            signature.NumArgumentDescs = 1;
            signature.pArgumentDescs = &arg;
            if (FAILED(nat_dev->CreateCommandSignature(&signature, nullptr, IID_PPV_ARGS(&indirect)))) return false;
        }

        // 2. Native Compute-PSO auf der RTX 4080 erzeugen
        const auto* native_bytes = &rr.dxil_bytecode;
        DxilCompileResult unoptimized;
        std::shared_ptr<const NativeShaderBinary> optimized;
        if (mode != NativeCompute::Default) {
            // Use the translator's large-source (-O0) path with the same small,
            // independently interpreted guest kernel in all test modes.
            auto source = rr.hlsl_source;
            source.append(256 * 1024, ' ');
            unoptimized = CompileHlslToSignedDxil(source, "CSMain", ShaderStage::Compute);
            if (!unoptimized.success || !unoptimized.signed_dxil) return false;
            native_bytes = &unoptimized.bytecode;
            if (mode == NativeCompute::AfterPasses) {
                ShaderDiskCache cache;
                optimized = OptimizeNativeCompute(cache, *native_bytes);
                if (!optimized || optimized->bytes == *native_bytes) return false;
                native_bytes = &optimized->bytes;
            }
        }
        D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
        cpd.pRootSignature = rs;
        cpd.CS = {native_bytes->data(), native_bytes->size()};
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
        D3D12_RESOURCE_DESC d_srv{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, total_srv_bytes + sizeof(groups), 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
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
        std::memcpy(static_cast<std::uint8_t*>(srv_ptr) + total_srv_bytes, &groups, sizeof(groups));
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
            if (indirect) cl->ExecuteIndirect(indirect.Get(), 1, srv_up, total_srv_bytes, nullptr, 0);
            else cl->Dispatch(groups.ThreadGroupCountX, groups.ThreadGroupCountY, groups.ThreadGroupCountZ);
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
        bool signaled = SUCCEEDED(queue->Signal(fence, fence_val));
        if (signaled && fence->GetCompletedValue() < fence_val) {
            HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            signaled = ev && SUCCEEDED(fence->SetEventOnCompletion(fence_val, ev)) &&
                WaitForSingleObject(ev, 10000u) == WAIT_OBJECT_0;
            if (ev) CloseHandle(ev);
        }
        const std::uint8_t* gpu_bytes = nullptr;
        const auto completed = fence->GetCompletedValue();
        bool all_match = signaled && completed != UINT64_MAX && completed >= fence_val &&
            SUCCEEDED(uav_rb->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint8_t**>(&gpu_bytes)))) && gpu_bytes;
        if (!all_match) std::fprintf(stderr, "[FAIL] DiffOracle '%s' GPU readback unavailable\n", kernel_name);
        for (std::size_t s = 0u; s < num_seeds && all_match; ++s) {
            Rdna2WaveState cpu{};
            if (!dispatch.serial_wave64 && dispatch.lds_blocks != 0u) cpu.lds.assign(dispatch.lds_blocks * 128u, 0u);
            cpu.srv0_bytes.assign(srv_stride, 0u);
            std::memcpy(cpu.srv0_bytes.data(), seed_inputs_srv[s].data(),
                        (std::min<std::size_t>)(seed_inputs_srv[s].size() * 4u, srv_stride));
            cpu.uav0_bytes.resize(uav_stride);
            for (std::size_t k = 0u; k < uav_stride / 4u; ++k) {
                const std::uint32_t sent = 0xDEADBEEFu;
                std::memcpy(cpu.uav0_bytes.data() + k * 4u, &sent, 4u);
            }

            std::string cpu_err;
            const auto wave_size = is_wave32 ? 32u : 64u;
            for (std::uint32_t group = 0; group < invocations / group_size && cpu_err.empty(); ++group) {
                const auto gx = group % groups.ThreadGroupCountX;
                const auto gy = group / groups.ThreadGroupCountX % groups.ThreadGroupCountY;
                const auto gz = group / (groups.ThreadGroupCountX * groups.ThreadGroupCountY);
                for (std::uint32_t base = 0; base < group_size && cpu_err.empty(); base += wave_size) {
                    cpu.InitializeComputeWave(is_wave32, group_size - base, gx);
                    cpu.sgpr[1] = gy;
                    cpu.sgpr[2] = gz;
                    // The synthetic FSPX has raw DispatchThreadID input in v0..v2.
                    for (std::uint32_t lane = 0; lane < cpu.valid_lane_count; ++lane) {
                        const auto i = base + lane;
                        cpu.vgpr[lane][0] = gx * num_threads_x + i % num_threads_x;
                        cpu.vgpr[lane][1] = gy * dispatch.threads_y + i / num_threads_x % dispatch.threads_y;
                        cpu.vgpr[lane][2] = gz * dispatch.threads_z + i / (num_threads_x * dispatch.threads_y);
                    }
                    if (!ExecuteRdna2Wave(isa_words, cpu, 200000u, &cpu_err) && cpu_err.empty())
                        cpu_err = "interpreter failed";
                }
            }
            if (!cpu_err.empty()) {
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

        if (gpu_bytes) uav_rb->Unmap(0u, nullptr);
        uav_rb->Release();
        uav_def->Release();
        uav_init_up->Release();
        srv_up->Release();
        pso->Release();

        if (all_match) {
            std::printf("[PASS] DiffOracle '%s': %zu seeds x %u threads (%u dwords/seed) -> 0 mismatches\n",
                        kernel_name, num_seeds, invocations, check_dwords);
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

    bool ok = TestSerialWaveEligibility();
    if (!ok) std::fprintf(stderr, "[FAIL] Independent Wave64 eligibility\n");

    {
        const std::vector<std::uint32_t> arithmetic{
            EncVop1(1, 2, 255), 0x00010010u,       // low shift 16 wraps to 0, high shift is 1
            EncVop1(1, 3, 255), 0x80000000u,
            EncVop1(1, 10, 255), 0x12345678u,
            EncVop1(1, 11, 255), 0x12345678u,
            EncVop3A0(775, 10), EncVop3A1(258, 257, 128),
            EncVop3A0(775, 11, 0, 11), EncVop3A1(258, 257, 128),
            EncVop3A0(364, 12), EncVop3A1(257, 130, 128),
            EncVop3A0(364, 13), EncVop3A1(257, 259, 128)
        };
        auto fixed = arithmetic;
        fixed.push_back(EncSopp(1, 0));
        Rdna2WaveState cpu{};
        cpu.InitializeComputeWave(false, 64);
        cpu.vgpr[0][1] = 0x80010001u;
        const bool exact = ExecuteRdna2Wave(fixed, cpu) &&
            cpu.vgpr[0][10] == 0x12340001u && cpu.vgpr[0][11] == 0x40005678u &&
            cpu.vgpr[0][12] == 0xffffffffu && cpu.vgpr[0][13] == 0x3fff7fffu;
        if (!exact) std::fprintf(stderr, "[FAIL] RDNA2 halfword shift or signed high multiply\n");
        ok &= exact;
        std::vector<std::uint32_t> kernel{EncMubuf0(12, false, true), EncMubuf1(0, 1)};
        kernel.insert(kernel.end(), arithmetic.begin(), arithmetic.end());
        kernel.insert(kernel.end(), {EncVop2(26, 20, 0, 132), EncMubuf0(30, true, false, 0),
                                     EncMubuf1(20, 10), EncSopp(1, 0)});
        ok &= h.RunBatchAndCompare("SignedHighMultiplyAndHalfwordShift", 64, false, kernel, rand_inputs, 4, 0.0f);
    }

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
        ok &= h.RunBatchAndCompare("NativeComputeDivergentO0", 64u, false, k1, rand_inputs, 1u, 0.0f, GpuDiffHarness::NativeCompute::BeforePasses);
        ok &= h.RunBatchAndCompare("NativeComputeDivergentAfterPasses", 64u, false, k1, rand_inputs, 1u, 0.0f, GpuDiffHarness::NativeCompute::AfterPasses);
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

    {
        // Separate LDS cell per lane gives a deterministic oracle for returning atomics.
        const std::vector<std::uint32_t> kernel = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u),
            EncVop3A0(335u, 2u), EncVop3A1(257u, 256u, 256u), // byte-align input:lane
            EncVop3A0(867u, 3u), EncVop3A1(257u, 256u, 128u), // variable bitfield mask
            EncVop1(59u, 4u, 257u),                           // signed leading matching bits
            EncVop2(26u, 5u, 0u, 130u),                      // v5 = lane * 4
            EncDs0(13u), EncDs1(5u, 1u, 0u),
            EncDs0(32u), EncDs1(5u, 2u, 10u),                // v10 = pre-add
            EncVop2(37u, 6u, 1u, 258u),                      // expected sum
            EncDs0(48u), EncDs1(5u, 6u, 11u) | (3u << 16),   // replace sum with mask
            EncDs0(43u), EncDs1(5u, 4u, 12u),                // v12 = mask before xor
            EncDs0(54u), EncDs1(5u, 0u, 13u),
            EncVop2(26u, 20u, 0u, 132u),
            EncMubuf0(30u, true, false, 0u), EncMubuf1(20u, 10u),
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("ReturningLdsAtomicsAndBitFields", 64u, false, kernel, rand_inputs, 4u, 0.0f);
        ok &= h.RunBatchAndCompare("NativeComputeLdsAtomicsAfterPasses", 64u, false, kernel, rand_inputs, 4u, 0.0f, GpuDiffHarness::NativeCompute::AfterPasses);
    }

    // Repeating a bit mask must leave the bit set. Signed extrema must
    // compare negative inputs as integers. The final stores also check GLC.
    for (const unsigned op : {48u, 49u, 50u, 51u, 53u, 54u, 55u, 56u, 57u, 58u, 59u}) {
        const std::vector<std::uint32_t> kernel = {
            EncMubuf0(12, false, true), EncMubuf1(0, 1),
            EncVop1(1, 2, 255), 0xDEADBEEFu, // initial memory and first CAS comparison
            EncVop2(26, 5, 0, 132),          // independent 16-byte record per lane
            EncMubuf0(op, true, false), EncMubuf1(5, 1),
            EncMubuf0(28, true, false, 4), EncMubuf1(5, 1),
            EncMubuf0(op, true, false) | (1u << 14), EncMubuf1(5, 1),
            EncMubuf0(28, true, false, 8), EncMubuf1(5, 1),
            EncSopp(1, 0)
        };
        const auto name = std::string("RawBufferAtomic_") + std::to_string(op);
        ok &= h.RunBatchAndCompare(name.c_str(), 64u, false, kernel, rand_inputs, 4u, 0.0f);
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

    // Two different original waves take different scalar paths at a tile boundary.
    // The write address uses all three dispatch IDs, and the result also records
    // the original group IDs, lane-zero value and masked population count.
    const std::vector<std::vector<std::uint32_t>> one_seed{{0u}};
    for (const auto& shape : {std::array{8u,16u,1u}, std::array{5u,7u,3u}, std::array{3u,2u,64u}}) {
        OracleDispatch dispatch{shape[1], shape[2], {2,2,2}, false, true};
        const auto width = 2u * shape[0], height = 2u * shape[1];
        const std::vector<std::uint32_t> kernel{
            EncVop3A0(323,3), EncVop3A1(258u,128u + height,257u),  // v3 = z * height + y
            EncVop3A0(323,3), EncVop3A1(259u,128u + width,256u),   // global linear index
            EncVop1(1,8,136u),                                    // v8 = 8
            EncVop2(27,9,0,129u),                                 // v9 = x & 1
            EncSopk(0,10,93), EncSopk(0,11,17),                   // recognizable skipped-wave result
            EncVopc(0xc1,8,257u),                                 // y < 8
            EncSop1(36,8,106),                                    // save EXEC; select in-bounds lanes
            EncSopp(8,4),                                         // skip both rendezvous when EXEC == 0
            EncVopc(0xc2,9,128), EncSop1(16,10,106),               // count even x among selected lanes
            EncVop3A0(864,11), EncVop3A1(259,128,128),             // lane-zero global index
            EncSop1(4,126,8),                                     // restore original EXEC (including tail)
            EncVop1(1,16,256), EncVop1(1,17,257), EncVop1(1,18,258),
            EncVop3A0(877,19), EncVop3A1(10,11,0),                 // s10 + s11 + group.x
            EncVop3A0(323,19), EncVop3A1(1,141,275),               // + 13 * group.y
            EncVop3A0(323,19), EncVop3A1(2,159,275),               // + 31 * group.z
            EncVop2(26,12,3,132),                                 // byte address: index * 16
            EncMubuf0(30,true,false), EncMubuf1(12,16),
            EncSopp(1,0)
        };
        for (bool indirect : {false, true}) {
            dispatch.indirect = indirect;
            const std::string name = "SerializedWave64_" + std::to_string(shape[0]) + "x" +
                std::to_string(shape[1]) + "x" + std::to_string(shape[2]) + (indirect ? "_Indirect" : "_Direct");
            ok &= h.RunBatchAndCompare(name.c_str(), shape[0], false, kernel, one_seed, 4, 0,
                                       GpuDiffHarness::NativeCompute::Default, dispatch);
        }
    }

    // =========================================================================
    // Kernel 6: Multi-Wave64 Klasse-C (numthreads=128, 2 virtuelle Wave64s) mit
    //           divergenter Anzahl an W64_Ballot / W64_ReadLaneUniform pro Wave
    //           vor s_barrier (CS_DefragHeap_ComputeRelocations-Regressionsmuster)
    // =========================================================================
    {
        std::vector<std::vector<std::uint32_t>> k6_in(16u, std::vector<std::uint32_t>(128u, 0u));
        for (std::size_t s = 0u; s < k6_in.size(); ++s) {
            for (std::size_t i = 0u; i < 128u; ++i) k6_in[s][i] = rng();
        }
        // dw 0..1:   v1 = srv[v0]
        // dw 2..3:   v2 = v0 << 2 (Byteadresse in LDS)
        // dw 4:      v_cmp_gt_u32 vcc, 64, v0 (Wave 0: vcc=~0, Wave 1: vcc=0)
        // dw 5:      s_and_saveexec_b64 s[4:5], vcc
        // dw 6:      s_cbranch_execz +13 (-> dw 20 else_wave1)
        // dw 7:      s_movk_i32 s6, 5 (Wave 0 durchlaeuft 5 Iterationen mit W64_Ballot + W64_ReadLaneUniform!)
        // dw 8:      loop_w0: v_and_b32 v3, 1, v1
        // dw 9:      v_cmp_eq_u32 vcc, 1, v3                (W64_Ballot #1)
        // dw 10:     s_bcnt1_i32_b64 s7, vcc
        // dw 11..12: v_readlane_b32 s8, v1, 63              (W64_ReadLaneUniform aus oberem Halb-Warp!)
        // dw 13:     v_readfirstlane_b32 s9, v1             (W64_ReadLaneUniform)
        // dw 14..15: v_add3_u32 v1, v1, s7, s8
        // dw 16:     v_xor_b32 v1, s9, v1
        // dw 17:     s_addk_i32 s6, -1
        // dw 18:     s_cmpk_gt_i32 s6, 0
        // dw 19:     s_cbranch_scc1 -12 (-> dw 8)
        // dw 20:     else_wave1: s_andn2_wrexec_b64 s[4:5], s[4:5]
        // dw 21:     s_cbranch_execz +8 (-> dw 30 merge_bar)
        // dw 22:     s_movk_i32 s6, 2 (Wave 1 durchlaeuft nur 2 Iterationen mit anderer Barrierenanzahl!)
        // dw 23:     loop_w1: v_cmp_gt_u32 vcc, v0, 96      (W64_Ballot)
        // dw 24:     s_bcnt1_i32_b64 s7, vcc
        // dw 25..26: v_readlane_b32 s8, v1, 32              (W64_ReadLaneUniform)
        // dw 27:     v_add_nc_u32 v1, s7, v1
        // dw 28:     v_add_nc_u32 v1, s8, v1
        // dw 29:     s_addk_i32 s6, -1; s_cmpk_gt_i32 s6, 0; s_cbranch_scc1
        const std::vector<std::uint32_t> k6 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 0..1:   v1 = srv[v0]
            EncVop2(26u, 2u, 0u, 130u),                                             // 2:      v2 = v0 << 2
            EncVopc(0xC4u, 0u, 128u + 64u),                                         // 3:      v_cmp_gt_u32 vcc, 64, v0
            EncSop1(36u, 4u, 106u),                                                 // 4:      s_and_saveexec_b64 s[4:5], vcc
            EncSopp(8u, 16),                                                        // 5:      s_cbranch_execz -> dw 22
            EncSopk(0u, 6u, 5),                                                     // 6:      s6 = 5
            EncVop2(27u, 3u, 1u, 129u),                                             // 7:      loop_w0: v3 = v1 & 1
            EncVopc(0xC2u, 3u, 129u),                                               // 8:      v_cmp_eq_u32 vcc, 1, v3
            EncSop1(16u, 7u, 106u),                                                 // 9:      s_bcnt1_i32_b64 s7, vcc
            EncVop3A0(864u, 8u), EncVop3A1(256u + 1u, 128u + 63u, 128u),            // 10..11: v_readlane_b32 s8, v1, 63
            EncVop1(2u, 9u, 256u + 1u),                                             // 12:     v_readfirstlane_b32 s9, v1
            EncVop3A0(877u, 1u), EncVop3A1(256u + 1u, 7u, 8u),                      // 13..14: v_add3_u32 v1, v1, s7, s8
            EncVop2(29u, 1u, 1u, 9u),                                               // 15:     v1 ^= s9
            EncSopk(15u, 6u, -1),                                                   // 16:     s6 -= 1
            EncSopk(5u, 6u, 0),                                                     // 17:     s_cmpk_gt_i32 s6, 0
            EncSopp(5u, -12),                                                       // 18:     s_cbranch_scc1 -> dw 7
            EncDs0(13u, 0u), EncDs1(2u, 1u, 0u),                                    // 19..20: ds_write_b32 [v2], v1 (Wave 0 schreibt LDS[0..63])
            EncSopp(0u, 0),                                                         // 21:     s_nop
            EncSop1(58u, 4u, 4u),                                                   // 22:     else_w1: s_andn2_wrexec_b64 s[4:5], s[4:5]
            EncSopp(8u, 10),                                                        // 23:     s_cbranch_execz -> dw 34
            EncSopk(0u, 6u, 2),                                                     // 24:     s6 = 2
            EncVopc(0xC4u, 0u, 255u), 96u,                                          // 25..26: loop_w1: v_cmp_gt_u32 vcc, 96, v0
            EncSop1(16u, 7u, 106u),                                                 // 27:     s_bcnt1_i32_b64 s7, vcc
            EncVop3A0(864u, 8u), EncVop3A1(256u + 1u, 128u + 32u, 128u),            // 28..29: v_readlane_b32 s8, v1, 32
            EncVop3A0(877u, 1u), EncVop3A1(256u + 1u, 7u, 8u),                      // 30..31: v_add3_u32 v1, v1, s7, s8
            EncSopk(15u, 6u, -1),                                                   // 32:     s6 -= 1
            EncSopk(5u, 6u, 0),                                                     // 33:     s_cmpk_gt_i32 s6, 0 -> wait: jump is next!
            EncSopp(5u, -10),                                                       // 34:     s_cbranch_scc1 -> dw 25 (34+1-10 = 25!)
            EncSop1(4u, 126u, 193u),                                                // 35:     merge: s_mov_b64 exec, -1
            EncSopp(10u, 0),                                                        // 36:     s_barrier!
            EncVop2(27u, 4u, 0u, 128u + 63u),                                       // 37:     v4 = v0 & 63
            EncVop2(26u, 4u, 4u, 130u),                                             // 38:     v4 = (v0 & 63) << 2
            EncDs0(54u, 0u), EncDs1(4u, 0u, 5u),                                    // 39..40: ds_read_b32 v5, [v4] (Wave 1 liest Wave 0s LDS!)
            EncVop2(37u, 1u, 5u, 256u + 1u),                                        // 41:     v1 += v5
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 42..43: store v1 -> uav[v0]
            EncSopp(1u, 0)                                                          // 44:     s_endpgm
        };
        // Fix branch offset at dw 23: target is merge at dw 35 -> offset = 35 - (23 + 1) = 11!
        auto k6_fixed = k6;
        k6_fixed[23] = EncSopp(8u, 11);
        ok &= h.RunBatchAndCompare("K6_MultiWave64DivergentClassCBallotAndSBarrier", 128u, false, k6_fixed, k6_in, 1u, 0.0f);
    }

    // =========================================================================
    // Kernel 7: Out-of-line LDS-Write bei hoeherem PC ohne s_barrier bei nt=64
    //           (CS_RelocateVfxStartIndexLocation / CS_DefragHeap_RelocateAllocations)
    // =========================================================================
    {
        // dw 0..1:   v1 = srv[v0]
        // dw 2:      v_cmp_eq_u32 vcc, 0, v0 (nur Thread 0)
        // dw 3:      s_and_saveexec_b64 s[4:5], vcc
        // dw 4:      s_cbranch_execnz +6 (-> dw 11 out_of_line_writer bei hoeherem PC!)
        // dw 5:      reconverge (PC=5 < PC=11!): s_mov_b64 exec, s[4:5] ... nein: s_or_b64 exec, exec, s[4:5] -> s_mov_b64 exec, -1
        // dw 6:      v3 = 0
        // dw 7..8:   ds_read_b32 v4, [v3] (Warp 1 MUSS auf Thread 0s ds_write bei PC=12..13 warten!)
        // dw 9:      v4 = v4 + v1
        // dw 10..11: store v4 -> uav[v0]; s_endpgm
        // dw 12..15: out_of_line_writer: v3 = 0; v5 = v1 ^ 0xA5A55A5A; ds_write_b32 [v3], v5; s_branch -> reconverge!
        const std::vector<std::uint32_t> k7 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 0..1:   v1 = srv[v0]
            EncVopc(0xC2u, 0u, 128u),                                               // 2:      v_cmp_eq_u32 vcc, 0, v0
            EncSop1(36u, 4u, 106u),                                                 // 3:      s_and_saveexec_b64 s[4:5], vcc
            EncSopp(9u, 8),                                                         // 4:      s_cbranch_execnz -> dw 13 (4+1+8=13)
            EncSop1(4u, 126u, 193u),                                                // 5:      reconverge: s_mov_b64 exec, -1
            EncVop1(1u, 3u, 128u),                                                  // 6:      v3 = 0
            EncDs0(54u, 0u), EncDs1(3u, 0u, 4u),                                    // 7..8:   ds_read_b32 v4, [v3]
            EncVop2(37u, 4u, 1u, 256u + 4u),                                        // 9:      v4 = v4 + v1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 4u, 0u),                 // 10..11: store v4 -> uav[v0]
            EncSopp(1u, 0),                                                         // 12:     s_endpgm
            EncVop1(1u, 3u, 128u),                                                  // 13:     writer: v3 = 0
            EncVop2(29u, 5u, 1u, 255u), 0xA5A55A5Au,                                // 14..15: v5 = v1 ^ 0xA5A55A5A
            EncDs0(13u, 0u), EncDs1(3u, 5u, 0u),                                    // 16..17: ds_write_b32 [v3], v5
            EncSopp(2u, -14),                                                       // 18:     s_branch -> dw 5 (18+1-14=5)
            EncSopp(1u, 0)                                                          // 19:     s_endpgm
        };
        // Prueft gezielt im Rumpf von CSMain (ohne Hilfsfunktionen), dass:
        // 1) der divergente ds_write_b32 (g_lds[...] = v5;) vor dem Lesen emittiert wird,
        // 2) alle Pfade danach rekonvergieren (entweder auf Tiefe 1 von CSMain oder in
        //    einem gemeinsamen if (_tgt == R)-Block, auf den der Schreibpfad _tgt = R setzt),
        // 3) unmittelbar auf diesem rekonvergierten Blockpfad (nicht in einem inneren
        //    bedingten Zweig) GroupMemoryBarrierWithGroupSync(); VOR v4 = g_lds[...] steht.
        const auto has_reconverged_barrier_before_k7_read = [](const std::string& src) -> bool {
            const std::size_t sig = src.find("void CSMain(");
            if (sig == std::string::npos) return false;
            const std::size_t open_brace = src.find('{', sig);
            if (open_brace == std::string::npos) return false;

            int depth = 0;
            int active_tgt_block_depth = -1;
            int active_tgt_id = -1;
            int writer_tgt_id = -1;
            int writer_next_tgt_id = -1;
            bool saw_divergent_write = false;
            bool in_reconverged_scope = false;
            bool barrier_ready_in_scope = false;
            bool verified_dependent_read = false;

            auto parse_int_after = [](std::string_view sv, std::string_view prefix) -> int {
                const std::size_t p = sv.find(prefix);
                if (p == std::string_view::npos) return -1;
                std::size_t i = p + prefix.size();
                while (i < sv.size() && sv[i] == ' ') ++i;
                int val = 0;
                bool any = false;
                while (i < sv.size() && sv[i] >= '0' && sv[i] <= '9') {
                    val = val * 10 + (sv[i] - '0');
                    any = true;
                    ++i;
                }
                return any ? val : -1;
            };

            std::size_t pos = open_brace;
            while (pos < src.size()) {
                const std::size_t eol = src.find('\n', pos);
                const std::string_view line = (eol == std::string::npos)
                    ? std::string_view(src).substr(pos)
                    : std::string_view(src).substr(pos, eol - pos);

                const int depth_before = depth;
                if (depth_before == 1) {
                    const int tid = parse_int_after(line, "if (_tgt == ");
                    if (tid >= 0) {
                        active_tgt_block_depth = 2;
                        active_tgt_id = tid;
                        in_reconverged_scope = (saw_divergent_write && writer_next_tgt_id == tid);
                        barrier_ready_in_scope = false;
                    }
                }

                const bool at_reconverged_block_level =
                    (depth_before == 1 && saw_divergent_write && writer_tgt_id < 0) ||
                    (active_tgt_block_depth == 2 && depth_before == 2 && in_reconverged_scope);

                if (at_reconverged_block_level &&
                    line.find("GroupMemoryBarrierWithGroupSync();") != std::string_view::npos) {
                    barrier_ready_in_scope = true;
                }

                // Dependent read of the LDS word, bounds-checked against the guest LDS size.
                if (line.find("v4 = ((_i) < ") != std::string_view::npos && line.find("g_lds[_i]") != std::string_view::npos) {
                    if (!saw_divergent_write || !at_reconverged_block_level || !barrier_ready_in_scope) {
                        return false;
                    }
                    verified_dependent_read = true;
                }

                for (char ch : line) {
                    if (ch == '{') ++depth;
                    else if (ch == '}') --depth;
                }

                if (line.find("] = v5;") != std::string_view::npos &&
                    line.find("g_lds[") != std::string_view::npos) {
                    if (std::max(depth_before, depth) >= 2) {
                        saw_divergent_write = true;
                        writer_tgt_id = active_tgt_id;
                        barrier_ready_in_scope = false;
                    }
                }

                if (saw_divergent_write && active_tgt_block_depth == 2 &&
                    active_tgt_id == writer_tgt_id) {
                    const int set_tid = parse_int_after(line, "_tgt = ");
                    if (set_tid >= 0) writer_next_tgt_id = set_tid;
                }

                if (active_tgt_block_depth == 2 && depth < 2) {
                    active_tgt_block_depth = -1;
                    active_tgt_id = -1;
                    in_reconverged_scope = false;
                    barrier_ready_in_scope = false;
                }

                if (depth <= 0) break;
                if (eol == std::string::npos) break;
                pos = eol + 1u;
            }
            return verified_dependent_read;
        };

        const auto k7_dxbc = BuildComputeFspxContainer(64u, false, k7);
        ParsedShaderContainer k7_parsed{};
        ParseShaderContainer(k7_dxbc.data(), k7_dxbc.size(), ShaderStage::Compute, k7_parsed);
        const auto k7_insts = DecodeRdna2Program(k7_parsed.rdna2_words, false);
        const auto k7_ssa = BuildSsaProgram(ShaderStage::Compute, k7_insts);
        const auto k7_w64 = ClassifyWave64Dependency(k7_parsed, k7_ssa);
        const auto k7_hlsl = EmitHlslFromSsa(k7_parsed, k7_ssa, 6u);
        if (!k7_w64.inject_lds_raw_barriers ||
            !has_reconverged_barrier_before_k7_read(k7_hlsl.source)) {
            std::fprintf(stderr, "[FAIL] K7 missing reconverged GroupMemoryBarrierWithGroupSync() before dependent ds_read_b32\n");
            ok = false;
        }

        // Gegenprobe: Wird genau diese injizierte Barriere im CSMain-Rumpf abgeschaltet,
        // waehrend vor CSMain weiterhin Hilfsfunktions-Barrieren (z. B. W64_Ballot) stehen,
        // wuerde ein naives find() trotzdem matchen, die Pfadpruefung schlaegt aber fehl.
        {
            const std::size_t cs_pos = k7_hlsl.source.find("void CSMain(");
            const std::string needle = "GroupMemoryBarrierWithGroupSync();";
            const std::size_t bar_pos = (cs_pos != std::string::npos)
                ? k7_hlsl.source.find(needle, cs_pos)
                : std::string::npos;
            if (bar_pos == std::string::npos) {
                std::fprintf(stderr, "[FAIL] K7 did not emit any barrier inside CSMain\n");
                ok = false;
            } else {
                std::string stripped = k7_hlsl.source;
                stripped.erase(bar_pos, needle.size());
                const std::string with_helper_barrier =
                    "void DummyHelper() { GroupMemoryBarrierWithGroupSync(); }\n" + stripped;
                if (has_reconverged_barrier_before_k7_read(stripped) ||
                    with_helper_barrier.find(needle) == std::string::npos ||
                    has_reconverged_barrier_before_k7_read(with_helper_barrier)) {
                    std::fprintf(stderr, "[FAIL] K7 counter-proof failed to reject disabled CSMain barrier\n");
                    ok = false;
                }
            }
        }
        ok &= h.RunBatchAndCompare("K7_OutOfLineUnbarrieredLdsLockstep64", 64u, false, k7, rand_inputs, 1u, 0.0f);
    }

    // =========================================================================
    // Kernel 8 & 9: 2D-Threadgruppen (8x8x1) Klasse C & Klasse B (SubWarp32)
    //   Auf RDNA2 sind Wave-Lanes zeilenweise linear ueber SV_GroupIndex belegt,
    //   waehrend D3D12 2D/3D-[numthreads(X,Y,Z)] in 2x2-Quads umsortiert
    //   (CS_InitDepthPyramidWithCpuOcclusion3x3_ / CS_DepthPyramid4_ / CS_DepthPyramid2_).
    // =========================================================================
    {
        const OracleDispatch disp_8x8{8u, 1u, {2u, 2u, 1u}, false, false};
        const std::vector<std::uint32_t> k8 = {
            EncVop2(26u, 3u, 1u, 132u),                                             // 0:      v3 = v1 << 4
            EncVop2(37u, 3u, 0u, 256u + 3u),                                        // 1:      v3 = v3 + v0 (dtid.y*16 + dtid.x)
            EncVop2(27u, 6u, 3u, 128u + 63u),                                       // 2:      v6 = v3 & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(6u, 4u, 0u),                 // 3..4:   v4 = srv[v6]
            EncVop2(27u, 5u, 1u, 129u),                                             // 5:      v5 = v1 & 1 (ungerade Zeilen iterieren)
            EncSopk(0u, 6u, 4),                                                     // 6:      s6 = 4 (Endlichkeitswaechter fuer Gegenprobe)
            EncVopc(0xC1u, 5u, 128u),                                               // 7:      loop: v_cmp_lt_u32 vcc, 0, v5 (W64_Ballot!)
            EncSop2(15u, 126u, 106u, 126u),                                         // 8:      s_and_b64 exec, exec, vcc
            EncSopp(8u, 6),                                                         // 9:      s_cbranch_execz -> dw 16
            EncVop2(37u, 4u, 4u, 255u), 0x11111111u,                                // 10..11: v4 += 0x11111111
            EncVop2(39u, 5u, 5u, 129u),                                             // 12:     v5 -= 1
            EncSopk(15u, 6u, -1),                                                   // 13:     s6 -= 1
            EncSopk(5u, 6u, 0),                                                     // 14:     s_cmpk_gt_i32 s6, 0
            EncSopp(5u, -9),                                                        // 15:     s_cbranch_scc1 -> dw 7
            EncSop1(4u, 126u, 193u),                                                // 16:     after: s_mov_b64 exec, -1
            EncDs0(53u, 8223u), EncDs1(4u, 0u, 7u),                                 // 17..18: ds_swizzle_b32 v7, v4 (xor 8 = Nachbarzeile)
            EncVop2(29u, 4u, 7u, 256u + 4u),                                        // 19:     v4 ^= v7
            EncDs0(53u, 1055u), EncDs1(4u, 0u, 8u),                                 // 20..21: ds_swizzle_b32 v8, v4 (xor 1 = Nachbarspalte)
            EncVop2(37u, 4u, 8u, 256u + 4u),                                        // 22:     v4 += v8
            EncVop3A0(864u, 8u), EncVop3A1(256u + 4u, 128u + 32u, 128u),            // 23..24: v_readlane_b32 s8, v4, 32 (erzwingt Klasse C)
            EncVop2(37u, 4u, 4u, 8u),                                               // 25:     v4 += s8
            EncMubuf0(28u, false, true, 0u), EncMubuf1(3u, 4u, 0u),                 // 26..27: uav[v3] = v4
            EncSopp(1u, 0)                                                          // 28:     s_endpgm
        };
        const auto k8_dxbc = BuildComputeFspxContainer(8u, false, k8, disp_8x8);
        ParsedShaderContainer k8_parsed{};
        ParseShaderContainer(k8_dxbc.data(), k8_dxbc.size(), ShaderStage::Compute, k8_parsed);
        const auto k8_insts = DecodeRdna2Program(k8_parsed.rdna2_words, false);
        const auto k8_ssa = BuildSsaProgram(ShaderStage::Compute, k8_insts);
        const auto k8_w64 = ClassifyWave64Dependency(k8_parsed, k8_ssa);
        const auto k8_hlsl = EmitHlslFromSsa(k8_parsed, k8_ssa, 6u);
        if (k8_w64.dep_class != Wave64DependencyClass::RequiresDualWarpBridge ||
            k8_w64.emitted_threads[0] != 64u || k8_w64.emitted_threads[1] != 1u || k8_w64.emitted_threads[2] != 1u ||
            k8_hlsl.source.find("[numthreads(64, 1, 1)]") == std::string::npos ||
            k8_hlsl.source.find("_odtid") == std::string::npos) {
            std::fprintf(stderr, "[FAIL] K8 2D Class-C shader did not linearize: class=%u orig=(%u,%u,%u) emit=(%u,%u,%u) serial=%d\n",
                         static_cast<unsigned>(k8_w64.dep_class),
                         k8_w64.orig_threads[0], k8_w64.orig_threads[1], k8_w64.orig_threads[2],
                         k8_w64.emitted_threads[0], k8_w64.emitted_threads[1], k8_w64.emitted_threads[2],
                         static_cast<int>(k8_w64.serial_independent_waves));
            ok = false;
        }
        ok &= h.RunBatchAndCompare("K8_2D_ClassC_LinearWave64LoopAndDsSwizzle_8x8", 8u, false, k8, rand_inputs, 1u, 0.0f,
                                   GpuDiffHarness::NativeCompute::Default, disp_8x8);
        ok &= h.RunBatchAndCompare("K8_2D_ClassC_LinearWave64AfterPasses_8x8", 8u, false, k8, rand_inputs, 1u, 0.0f,
                                   GpuDiffHarness::NativeCompute::AfterPasses, disp_8x8);

    // =========================================================================
    // Kernel 8b (PKT-25): RDNA2 BVH Hardware Ray-Intersection (image_bvh_intersect_ray
    //                     0xE6 & image_bvh64_intersect_ray 0xE7) auf Box16, Box32
    //                     (inkl. 0xFFFFFFFF/-Inf/NaN-Miss), Sortierung & Woop-Dreieck.
    // =========================================================================
    {
        auto f32u = [](float v) -> std::uint32_t {
            std::uint32_t u = 0u;
            std::memcpy(&u, &v, 4u);
            return u;
        };
        auto f16p = [](std::uint16_t lo, std::uint16_t hi) -> std::uint32_t {
            return static_cast<std::uint32_t>(lo) | (static_cast<std::uint32_t>(hi) << 16);
        };
        constexpr std::uint16_t kH0 = 0x0000u;     // 0.0
        constexpr std::uint16_t kH1 = 0x3C00u;     // 1.0
        constexpr std::uint16_t kH2 = 0x4000u;     // 2.0
        constexpr std::uint16_t kH3 = 0x4200u;     // 3.0
        constexpr std::uint16_t kH4 = 0x4400u;     // 4.0
        constexpr std::uint16_t kHm1 = 0xBC00u;    // -1.0
        constexpr std::uint16_t kHm4 = 0xC400u;    // -4.0
        constexpr std::uint16_t kHNan = 0x7E00u;   // qNaN FP16

        std::vector<std::vector<std::uint32_t>> bvh_seeds(16u);
        for (std::uint32_t s = 0u; s < 16u; ++s) {
            auto& b = bvh_seeds[s];
            b.assign(64u, 0u);
            // Node 0 (bytes 0..63, kind=0): Woop Triangle verts: 0=(-1,-1,2), 1=(7,-1,2), 2=(-1,7,2)
            b[0] = f32u(-1.0f); b[1] = f32u(-1.0f); b[2]  = f32u(2.0f);
            b[3] = f32u( 7.0f); b[4] = f32u(-1.0f); b[5]  = f32u(2.0f);
            b[6] = f32u(-1.0f); b[7] = f32u( 7.0f); b[8]  = f32u(2.0f);
            b[9] = f32u(-1.0f); b[10] = f32u(7.0f); b[11] = f32u(4.0f);
            b[15] = 0x04040404u; // byte 60: vi=0, vj=1 -> vf=2 -> vmap[0]=0x210

            // Node 1 (bytes 64..127, dword 16..31, kind=4): Box16 4 children
            b[16] = 0x101u + s;
            b[17] = 0x102u + s;
            b[18] = 0x103u + s;
            b[19] = 0x104u + s;
            // Box 0: [0..2, 0..2, 3..4] (enter=3.0, HIT)
            b[20] = f16p(kH0, kH0); b[21] = f16p(kH3, kH2); b[22] = f16p(kH2, kH4);
            // Box 1: [0..2, 0..2, 1..2] (enter=1.0, closer HIT -> sorted moves before Box 0)
            b[23] = f16p(kH0, kH0); b[24] = f16p(kH1, kH2); b[25] = f16p(kH2, kH2);
            // Box 2: [-4..-1, -4..-1, -4..-1] (behind ray -> MISS 0xFFFFFFFF)
            b[26] = f16p(kHm4, kHm4); b[27] = f16p(kHm4, kHm1); b[28] = f16p(kHm1, kHm1);
            // Box 3: [qNaN, ...] -> MISS 0xFFFFFFFF
            b[29] = f16p(kHNan, kH0); b[30] = f16p(kH0, kH2); b[31] = f16p(kH2, kH2);

            // Node 2 (bytes 128..255, dword 32..63, kind=5): Box32 4 children
            b[32] = 0x201u + s;
            b[33] = 0xFFFFFFFFu; // invalid child sentinel
            b[34] = 0x203u + s;
            b[35] = 0x204u + s;
            // Box 0 (dw 36..41): [0..4, 0..4, 4..6] (enter=4.0, HIT)
            b[36] = f32u(0.0f); b[37] = f32u(0.0f); b[38] = f32u(4.0f);
            b[39] = f32u(4.0f); b[40] = f32u(4.0f); b[41] = f32u(6.0f);
            // Box 1 (dw 42..47): [0..4, 0..4, 1..2] (skipped via child==0xFFFFFFFF)
            b[42] = f32u(0.0f); b[43] = f32u(0.0f); b[44] = f32u(1.0f);
            b[45] = f32u(4.0f); b[46] = f32u(4.0f); b[47] = f32u(2.0f);
            // Box 2 (dw 48..53): [0..4, 0..4, 2..3] (enter=2.0, HIT)
            b[48] = f32u(0.0f); b[49] = f32u(0.0f); b[50] = f32u(2.0f);
            b[51] = f32u(4.0f); b[52] = f32u(4.0f); b[53] = f32u(3.0f);
            // Box 3 (dw 54..59): [-Inf .. -Inf] degenerate box -> MISS
            b[54] = 0xFF800000u; b[55] = f32u(0.0f); b[56] = f32u(1.0f);
            b[57] = 0xFF800000u; b[58] = f32u(2.0f); b[59] = f32u(2.0f);
        }

        // Lane selects ray/node case via (v0 & 3):
        //   0: Box16 (ptr=12), ray=(0,0,0) -> sorted [0x102, 0x101, -1, -1] vs unsorted [0x101, 0x102, -1, -1]
        //   1: Box32 (ptr=21), ray=(0,0,0) -> sorted [0x203, 0x201, -1, -1] vs unsorted [0x201, -1, 0x203, -1]
        //   2: Tri0  (ptr=0),  ray=(0,0,0) -> HIT
        //   3: Tri0  (ptr=0),  ray=(-4,-4,4) -> MISS (outside & behind)
        const std::vector<std::uint32_t> k_bvh = {
            EncSop1(3u, 4u, 128u),                                                  // s4 = 0
            EncSop1(3u, 5u, 255u), 0x80000000u,                                     // s5 = sort bit
            EncSop1(3u, 8u, 128u),                                                  // s8 = 0
            EncSop1(3u, 9u, 128u),                                                  // s9 = 0 (unsorted)

            EncVop2(27u, 1u, 0u, 131u),                                             // v1 = v0 & 3 (case)
            // Compute ptr_lo in v2, v4 (for 0xE7 vaddr=v[2..13], 0xE6 vaddr=v[4..14]):
            // Case 0->12, Case 1->21, Case 2/3->0
            EncVopc(0xC2u, 1u, 128u),                                               // vcc = (v1 == 0)
            EncVop1(1u, 2u, 128u),                                                  // v2 = 0
            EncVop1(1u, 14u, 128u + 12u),                                           // v14 = 12
            EncVop2(1u, 2u, 14u, 256u + 2u),                                        // v2 = vcc ? 12 : 0
            EncVopc(0xC2u, 1u, 129u),                                               // vcc = (v1 == 1)
            EncVop1(1u, 14u, 128u + 21u),                                           // v14 = 21
            EncVop2(1u, 2u, 14u, 256u + 2u),                                        // v2 = vcc ? 21 : v2
            EncVop1(1u, 3u, 128u),                                                  // v3 = ptr_hi = 0
            EncVop1(1u, 4u, 255u), f32u(8.0f),                                      // v4 = tmax = 8.0
            EncVop1(1u, 5u, 128u),                                                  // v5 = orig.x = 0
            EncVop1(1u, 6u, 128u),                                                  // v6 = orig.y = 0
            EncVop1(1u, 7u, 128u),                                                  // v7 = orig.z = 0
            EncVopc(0xC2u, 1u, 128u + 3u),                                          // vcc = (v1 == 3)
            EncVop1(1u, 14u, 255u), f32u(-4.0f),                                    // v14 = -4.0f
            EncVop2(1u, 5u, 14u, 256u + 5u),                                        // v5 = vcc ? -4 : 0
            EncVop2(1u, 6u, 14u, 256u + 6u),                                        // v6 = vcc ? -4 : 0
            EncVop1(1u, 14u, 255u), f32u(4.0f),                                     // v14 = 4.0f
            EncVop2(1u, 7u, 14u, 256u + 7u),                                        // v7 = vcc ? 4 : 0
            EncVop1(1u, 8u, 255u), f32u(0.5f),                                      // v8 = dir.x = 0.5
            EncVop1(1u, 9u, 255u), f32u(0.5f),                                      // v9 = dir.y = 0.5
            EncVop1(1u, 10u, 255u), f32u(1.0f),                                     // v10 = dir.z = 1.0
            EncVop1(1u, 11u, 255u), f32u(2.0f),                                     // v11 = inv.x = 2.0
            EncVop1(1u, 12u, 255u), f32u(2.0f),                                     // v12 = inv.y = 2.0
            EncVop1(1u, 13u, 255u), f32u(1.0f),                                     // v13 = inv.z = 1.0

            // 1. image_bvh64_intersect_ray v[16:19], v[2:13], s[4:7] (sorted!)
            EncMimg0(0xE7u, 0xFu, 1u, 0u, true), EncMimg1(2u, 16u, 1u, 0u),
            // Shift 11 vaddrs into v[3:13] so 0xE6 (ptr_lo @ v3, tmax @ v4, ...) reuses v[4..13] cleanly!
            EncVop1(1u, 3u, 256u + 2u),                                             // v3 = ptr_lo
            // 2. image_bvh_intersect_ray v[20:23], v[3:13], s[8:11] (unsorted!)
            EncMimg0(0xE6u, 0xFu, 1u, 0u, true), EncMimg1(3u, 20u, 2u, 0u),

            // Store 8 dwords per lane into uav[v0 << 5]:
            EncVop2(26u, 14u, 0u, 128u + 5u),                                       // v14 = v0 << 5 (32 bytes)
            EncMubuf0(30u, true, false, 0u), EncMubuf1(14u, 16u, 0u),               // uav[0..15] = v[16:19]
            EncMubuf0(30u, true, false, 16u), EncMubuf1(14u, 20u, 0u),              // uav[16..31] = v[20:23]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_BvhIntersectRay64And32", 64u, false, k_bvh, bvh_seeds, 8u, 0.0f);
    }

    // =========================================================================
    // Kernel 8c (PKT-25): Neue ALU/DS/Global-Instruktionen (v_mad_u64_u32,
    //                     v_sub_co_ci_u32, v_subrev_co_ci_u32, v_add_f64 +
    //                     v_cvt_f32_f64, ds_bpermute_b32, ds_write_b16/ds_read_u16,
    //                     global_load_dwordx4, global_atomic_fmin/fmax).
    // =========================================================================
    {
        const std::vector<std::uint32_t> k_ops = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(27u, 2u, 0u, 128u + 63u),                                       // v2 = lane
            EncVop2(37u, 2u, 2u, 129u),                                             // v2 = lane + 1
            EncVop2(27u, 2u, 2u, 128u + 63u),                                       // v2 = (lane+1)&63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 2u, 0u),                 // v2 = srv[(lane+1)&63]

            // 1. v_sub_co_ci_u32 & v_subrev_co_ci_u32
            EncVopc(0xC1u, 2u, 256u + 1u),                                          // vcc = (v1 < v2)
            EncVop2(41u, 3u, 2u, 256u + 1u),                                        // v3 = v1 - v2 - vcc_in (writes vcc)
            EncVop2(42u, 4u, 2u, 256u + 1u),                                        // v4 = v2 - v1 - vcc_in (writes vcc)

            // 2. v_add_f64 + v_cvt_f32_f64 on exact [1,2) and [2,4) doubles (8-bit mantissa -> 0 ULP)
            EncVop1(1u, 10u, 128u),                                                 // v10 = 0
            EncVop2(27u, 11u, 1u, 255u), 0x000000FFu,                               // v11 = v1 & 0xFF
            EncVop2(26u, 11u, 11u, 128u + 12u),                                     // v11 <<= 12
            EncVop2(28u, 11u, 11u, 255u), 0x3FF00000u,                              // v[10:11] = f64(1 + k/256)
            EncVop1(1u, 12u, 128u),                                                 // v12 = 0
            EncVop2(27u, 13u, 2u, 255u), 0x000000FFu,
            EncVop2(26u, 13u, 13u, 128u + 12u),
            EncVop2(28u, 13u, 13u, 255u), 0x40000000u,                              // v[12:13] = f64(2 + m/256)
            EncVop3A0(356u, 10u), EncVop3A1(256u + 10u, 256u + 12u, 128u),          // v_add_f64 v[10:11], v[10:11], v[12:13]
            EncVop1(15u, 5u, 256u + 10u),                                           // v5 = v_cvt_f32_f64(v[10:11])

            // 3. v_mad_u64_u32 v[6:7], s[10:11], v1, v2, v[10:11] (v11 carries bits [31:20])
            EncVop1(1u, 14u, 256u + 1u),                                            // v14 = v1
            EncVop2(27u, 15u, 2u, 255u), 0x000000FFu,                               // v15 = v2 & 0xFF
            EncVop3B0(374u, 6u, 10u), EncVop3A1(256u + 1u, 256u + 2u, 256u + 14u),  // v[6:7], s[10:11] = v1*v2 + v[14:15]
            EncVop1(1u, 8u, 10u),                                                   // v8 = s10 (carry_out lo mask)

            // 4. ds_write_b16 + s_barrier + ds_read_u16 + ds_bpermute_b32
            EncVop2(26u, 16u, 0u, 129u),                                            // v16 = v0 << 1 (lane*2 byte addr)
            EncDs0(31u, 0u), EncDs1(16u, 1u, 0u),                                   // ds_write_b16 [v16], v1
            EncSopp(10u, 0),                                                        // s_barrier
            EncVop2(38u, 17u, 0u, 128u + 63u),                                      // v17 = 63 - lane
            EncVop2(26u, 17u, 17u, 129u),                                           // v17 = (63 - lane) << 1
            EncDs0(60u, 0u), EncDs1(17u, 0u, 9u),                                   // ds_read_u16 v9, [v17]
            EncVop2(29u, 17u, 0u, 128u + 5u),                                       // v17 = lane ^ 5
            EncVop2(26u, 17u, 17u, 130u),                                           // v17 = (lane ^ 5) << 2
            EncDs0(179u, 0u), EncDs1(17u, 9u, 10u),                                 // ds_bpermute_b32 v10, [v17], v9

            // 5. global_load_dwordx4 from srv0[v18] -> v[20:23]
            EncVop2(27u, 18u, 0u, 128u + 7u),                                       // v18 = lane & 7
            EncVop2(26u, 18u, 18u, 128u + 4u),                                      // v18 <<= 4 (0..112 byte offset in srv0)
            EncVop1(1u, 19u, 128u),                                                 // v19 = 0
            EncGlobal0(14u, 0), EncGlobal1(18u, 20u),                               // global_load_dwordx4 v[20:23], v[18:19], off

            // 6. Store results into uav[lane * 64 + 0..63] + test global_atomic_fmin / global_atomic_fmax
            EncVop2(26u, 28u, 0u, 128u + 6u),                                       // v28 = lane << 6 (64B stride)
            EncVop1(1u, 29u, 128u),                                                 // v29 = 0
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 3u, 0u),                // uav[+0..15]  = v[3:6]
            EncMubuf0(30u, true, false, 16u), EncMubuf1(28u, 7u, 0u),               // uav[+16..31] = v[7:10]
            EncMubuf0(30u, true, false, 32u), EncMubuf1(28u, 20u, 0u),              // uav[+32..47] = v[20:23]

            EncVop1(1u, 11u, 255u), 0x41800000u,                                    // v11 = 16.0f
            EncGlobal0(28u, 48), EncGlobal1(28u, 0u, 11u),                          // global_store_dword [+48], 16.0f
            EncGlobal0(28u, 52), EncGlobal1(28u, 0u, 11u),                          // global_store_dword [+52], 16.0f
            EncVop2(27u, 12u, 1u, 128u + 31u),                                      // v12 = v1 & 31
            EncVop2(37u, 12u, 12u, 129u),                                           // v12 = (v1 & 31) + 1
            EncVop1(5u, 12u, 256u + 12u),                                           // v12 = v_cvt_f32_i32(v12)
            EncVop2(27u, 13u, 2u, 128u + 31u),
            EncVop2(37u, 13u, 13u, 129u),
            EncVop1(5u, 13u, 256u + 13u),                                           // v13 = float((v2 & 31) + 1)
            EncGlobal0(63u, 48, true), EncGlobal1(28u, 24u, 12u),                   // global_atomic_fmin v24, v[28:29], v12, off +48 glc
            EncGlobal0(64u, 52, true), EncGlobal1(28u, 25u, 13u),                   // global_atomic_fmax v25, v[28:29], v13, off +52 glc
            EncGlobal0(29u, 56), EncGlobal1(28u, 0u, 24u),                          // global_store_dwordx2 [+56], v[24:25]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_NewAluDsGlobalOpcodes", 64u, false, k_ops, rand_inputs, 16u, 0.0f);
    }

    // =========================================================================
    // Kernel 8d (PKT-25): Syntactically exitless natural loop inside dead branch
    //                     (must produce valid DXIL with loop guard + exact active output)
    // =========================================================================
    {
        const std::vector<std::uint32_t> k_exitless_w32 = {
            EncVop2(27u, 2u, 0u, 128u + 63u),                                       // 0:     v2 = v0 & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 1u, 0u),                 // 1..2:  v1 = srv[v2]
            EncSop1(3u, 12u, 126u),                                                 // 3:     s12 = exec_lo
            EncVopc(0x94u, 0u, 128u),                                               // 4:     v_cmpx_gt_i32 0, v0 (false for v0 >= 0)
            EncSopp(8u, 2),                                                         // 5:     s_cbranch_execz +2 (-> 8)
            EncVop2(37u, 1u, 1u, 129u),                                             // 6:     v1 = v1 + 1 (exitless natural loop)
            EncSopp(2u, -2),                                                        // 7:     s_branch -2 (-> 6)
            EncSop1(3u, 126u, 12u),                                                 // 8:     exec_lo = s12
            EncVop2(37u, 1u, 1u, 128u + 7u),                                        // 9:     v1 = v1 + 7
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 10..11: uav[v0] = v1
            EncSopp(1u, 0)                                                          // 12:    s_endpgm
        };
        ok &= h.RunBatchAndCompare("PKT25_ExitlessDeadBranchLoop_W32", 64u, true, k_exitless_w32, rand_inputs, 1u, 0.0f);

        const std::vector<std::uint32_t> k_exitless_w64 = {
            EncVop2(27u, 2u, 0u, 128u + 63u),                                       // 0:     v2 = v0 & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 1u, 0u),                 // 1..2:  v1 = srv[v2]
            EncSop1(4u, 12u, 126u),                                                 // 3:     s[12:13] = exec
            EncVopc(0x94u, 0u, 128u),                                               // 4:     v_cmpx_gt_i32 0, v0
            EncSopp(8u, 2),                                                         // 5:     s_cbranch_execz +2 (-> 8)
            EncVop2(37u, 1u, 1u, 129u),                                             // 6:     v1 = v1 + 1 (exitless natural loop)
            EncSopp(2u, -2),                                                        // 7:     s_branch -2 (-> 6)
            EncSop1(4u, 126u, 12u),                                                 // 8:     exec = s[12:13]
            EncVop2(37u, 1u, 1u, 128u + 7u),                                        // 9:     v1 = v1 + 7
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 10..11: uav[v0] = v1
            EncSopp(1u, 0)                                                          // 12:    s_endpgm
        };
        ok &= h.RunBatchAndCompare("PKT25_ExitlessDeadBranchLoop_W64", 64u, false, k_exitless_w64, rand_inputs, 1u, 0.0f);

        const std::vector<std::uint32_t> k_exitless_w64_barrier = {
            EncVop2(27u, 2u, 0u, 128u + 63u),                                       // 0:     v2 = v0 & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 1u, 0u),                 // 1..2:  v1 = srv[v2]
            EncSop1(4u, 12u, 126u),                                                 // 3:     s[12:13] = exec
            EncVopc(0x94u, 0u, 128u),                                               // 4:     v_cmpx_gt_i32 0, v0
            EncSopp(8u, 2),                                                         // 5:     s_cbranch_execz +2 (-> 8)
            EncVop2(37u, 1u, 1u, 129u),                                             // 6:     v1 = v1 + 1 (exitless natural loop)
            EncSopp(2u, -2),                                                        // 7:     s_branch -2 (-> 6)
            EncSop1(4u, 126u, 12u),                                                 // 8:     exec = s[12:13]
            EncSopp(10u, 0),                                                        // 9:     s_barrier (triggers multi_vw64_sync)
            EncVop2(37u, 1u, 1u, 128u + 7u),                                        // 10:    v1 = v1 + 7
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // 11..12: uav[v0] = v1
            EncSopp(1u, 0)                                                          // 13:    s_endpgm
        };
        ok &= h.RunBatchAndCompare("PKT25_ExitlessDeadBranchLoop_W64Sync", 128u, false, k_exitless_w64_barrier, rand_inputs, 1u, 0.0f);
    }

        // Gegenprobe auf echtem D3D12-Geraet (RTX 4080 & WARP):
        // Wird [numthreads(64, 1, 1)] wieder auf das ungeflattete [numthreads(8, 8, 1)] mit rohem dtid
        // zurueckgesetzt, vertauscht die 2D-Quad-Wave-Belegung von D3D12 die Lanes in W64_Ballot & ds_swizzle_b32.
        {
            std::string broken_hlsl = k8_hlsl.source;
            const auto nt_pos = broken_hlsl.find("[numthreads(64, 1, 1)]");
            const auto od_pos = broken_hlsl.find("v0 = _odtid.x; v1 = _odtid.y; v2 = _odtid.z;");
            if (nt_pos == std::string::npos || od_pos == std::string::npos) {
                std::fprintf(stderr, "[FAIL] K8 counter-proof failed to locate flattened HLSL markers\n");
                ok = false;
            } else {
                broken_hlsl.replace(nt_pos, std::strlen("[numthreads(64, 1, 1)]"), "[numthreads(8, 8, 1)]");
                const auto od_pos2 = broken_hlsl.find("v0 = _odtid.x; v1 = _odtid.y; v2 = _odtid.z;");
                broken_hlsl.replace(od_pos2, std::strlen("v0 = _odtid.x; v1 = _odtid.y; v2 = _odtid.z;"),
                                    "v0 = dtid.x; v1 = dtid.y; v2 = dtid.z;");
                const auto broken_dxil = CompileHlslToSignedDxil(broken_hlsl, "CSMain", ShaderStage::Compute, 6u);
                D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{h.rs, {broken_dxil.bytecode.data(), broken_dxil.bytecode.size()}};
                Microsoft::WRL::ComPtr<ID3D12PipelineState> broken_pso;
                if (!broken_dxil.success || FAILED(h.nat_dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&broken_pso)))) {
                    std::fprintf(stderr, "[FAIL] K8 counter-proof failed to compile/create unflattened PSO\n");
                    ok = false;
                } else {
                    D3D12_HEAP_PROPERTIES hp_up{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_RESOURCE_DESC rd_srv{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 512u, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
                    D3D12_RESOURCE_DESC rd_uav{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 1024u, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
                    Microsoft::WRL::ComPtr<ID3D12Resource> b_srv, b_uav, b_rb;
                    h.nat_dev->CreateCommittedResource(&hp_up, D3D12_HEAP_FLAG_NONE, &rd_srv, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&b_srv));
                    h.nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &rd_uav, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&b_uav));
                    h.nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rd_srv, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b_rb));
                    // Resize b_rb to 1024B
                    b_rb.Reset();
                    D3D12_RESOURCE_DESC rd_rb = rd_srv;
                    rd_rb.Width = 1024u;
                    h.nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rd_rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&b_rb));
                    void* mp = nullptr;
                    b_srv->Map(0u, nullptr, &mp);
                    std::memcpy(mp, rand_inputs[0].data(), 256u);
                    b_srv->Unmap(0u, nullptr);

                    h.alloc->Reset();
                    h.cl->Reset(h.alloc, broken_pso.Get());
                    h.cl->SetComputeRootSignature(h.rs);
                    h.cl->SetComputeRootShaderResourceView(0u, b_srv->GetGPUVirtualAddress());
                    h.cl->SetComputeRootUnorderedAccessView(1u, b_uav->GetGPUVirtualAddress());
                    h.cl->Dispatch(2u, 2u, 1u);
                    D3D12_RESOURCE_BARRIER br{};
                    br.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    br.Transition = {b_uav.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    h.cl->ResourceBarrier(1u, &br);
                    h.cl->CopyBufferRegion(b_rb.Get(), 0u, b_uav.Get(), 0u, 1024u);
                    h.cl->Close();
                    ID3D12CommandList* cls[1] = {h.cl};
                    h.queue->ExecuteCommandLists(1u, cls);
                    ++h.fence_val;
                    h.queue->Signal(h.fence, h.fence_val);
                    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    h.fence->SetEventOnCompletion(h.fence_val, ev);
                    WaitForSingleObject(ev, 5000u);
                    CloseHandle(ev);

                    Rdna2WaveState ref{};
                    ref.srv0_bytes.assign(512u, 0u);
                    std::memcpy(ref.srv0_bytes.data(), rand_inputs[0].data(), 256u);
                    ref.uav0_bytes.assign(1024u, 0u);
                    for (std::uint32_t g = 0u; g < 4u; ++g) {
                        const std::uint32_t gx = g & 1u, gy = g >> 1u;
                        ref.InitializeComputeWave(false, 64u, gx);
                        ref.sgpr[1] = gy;
                        ref.sgpr[2] = 0u;
                        for (std::uint32_t l = 0u; l < 64u; ++l) {
                            ref.vgpr[l][0] = gx * 8u + (l % 8u);
                            ref.vgpr[l][1] = gy * 8u + (l / 8u);
                            ref.vgpr[l][2] = 0u;
                        }
                        ExecuteRdna2Wave(k8, ref, 200000u, nullptr);
                    }
                    const std::uint32_t* broken_dw = nullptr;
                    b_rb->Map(0u, nullptr, reinterpret_cast<void**>(const_cast<std::uint32_t**>(&broken_dw)));
                    const auto* ref_dw = reinterpret_cast<const std::uint32_t*>(ref.uav0_bytes.data());
                    bool saw_quad_swizzle_corruption = false;
                    for (std::uint32_t i = 0u; i < 256u; ++i) {
                        if (broken_dw[i] != ref_dw[i]) {
                            saw_quad_swizzle_corruption = true;
                            break;
                        }
                    }
                    b_rb->Unmap(0u, nullptr);
                    if (!saw_quad_swizzle_corruption) {
                        std::fprintf(stderr, "[FAIL] K8 counter-proof did NOT detect D3D12 2D quad-swizzle corruption on unflattened [numthreads(8,8,1)]\n");
                        ok = false;
                    }
                }
            }
        }

        // Kernel 9: 2D SubWarp32 (ds_swizzle_b32 + dpp16 row_mirror) in Wave32 & Wave64 ohne Cross-Half-Ops
        const std::vector<std::uint32_t> k9 = {
            EncVop2(26u, 3u, 1u, 132u),                                             // 0:    v3 = v1 << 4
            EncVop2(37u, 3u, 0u, 256u + 3u),                                        // 1:    v3 = v3 + v0
            EncVop2(27u, 6u, 3u, 128u + 63u),                                       // 2:    v6 = v3 & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(6u, 4u, 0u),                 // 3..4: v4 = srv[v6]
            EncDs0(53u, 8223u), EncDs1(4u, 0u, 7u),                                 // 5..6: ds_swizzle_b32 v7, v4 (xor 8)
            EncVop2(37u, 4u, 7u, 0xFAu), EncDpp16W1(4u, 0x140u, true),              // 7..8: v4 = dpp16_row_mirror(v4) + v7
            EncMubuf0(28u, false, true, 0u), EncMubuf1(3u, 4u, 0u),                 // 9..10: uav[v3] = v4
            EncSopp(1u, 0)                                                          // 11:   s_endpgm
        };
        ok &= h.RunBatchAndCompare("K9a_2D_SubWarp32_Wave32_DsSwizzleDpp_8x8", 8u, true, k9, rand_inputs, 1u, 0.0f,
                                   GpuDiffHarness::NativeCompute::Default, disp_8x8);
        ok &= h.RunBatchAndCompare("K9b_2D_SubWarp32_Wave64_DsSwizzleDpp_8x8", 8u, false, k9, rand_inputs, 1u, 0.0f,
                                   GpuDiffHarness::NativeCompute::Default, disp_8x8);
    }

    // =========================================================================
    // PKT-25: wave64 semantics that a split into two wave32 halves must preserve.
    // =========================================================================
    {
        // ds_bpermute_b32 with source lanes in the other half: GFX10 wave64 permutes per
        // 32-lane half, so lane l reads lane (l & 32) | ((l ^ 33) & 31).
        const std::vector<std::uint32_t> k_bperm = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(29u, 2u, 0u, 128u + 33u),                                       // v2 = 33 ^ lane
            EncVop2(26u, 2u, 2u, 130u),                                             // v2 <<= 2
            EncDs0(179u, 0u), EncDs1(2u, 1u, 3u),                                   // ds_bpermute_b32 v3, v2, v1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 3u, 0u),                 // uav[lane] = v3
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_Wave64BpermuteHalfLocal_SplitHalves", 64u, false, k_bperm, rand_inputs, 1u, 0.0f);
        // The same permute inside a class C program (v_readfirstlane forces the wave64 bridge).
        std::vector<std::uint32_t> k_bperm_c = {EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),
                                                EncVop1(2u, 4u, 256u + 1u)};       // v_readfirstlane_b32 s4, v1
        k_bperm_c.insert(k_bperm_c.end(), k_bperm.begin() + 2, k_bperm.end());
        ok &= h.RunBatchAndCompare("PKT25_Wave64BpermuteHalfLocal_Bridge", 64u, false, k_bperm_c, rand_inputs, 1u, 0.0f);

        // v_readfirstlane_b32 returns the first active lane of all 64 lanes to both halves.
        const std::vector<std::uint32_t> k_rfl = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop1(2u, 4u, 256u + 1u),                                             // s4 = readfirstlane(v1)
            EncVop1(1u, 3u, 4u),                                                    // v3 = s4
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 3u, 0u),                 // uav[lane] = v3
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_Wave64ReadFirstLaneBothHalves", 64u, false, k_rfl, rand_inputs, 1u, 0.0f);

        // A workgroup barrier behind s_cbranch_execz where only lanes 32..63 of the first wave64 are
        // active. Hardware skips nothing (EXEC != 0); a wave32 half with an empty mask must not skip
        // the barrier either.
        const std::vector<std::uint32_t> k_bar = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(26u, 5u, 0u, 130u),                                             // v5 = lane << 2
            EncVop2(29u, 6u, 0u, 129u),                                             // v6 = lane ^ 1
            EncVop2(26u, 6u, 6u, 130u),                                             // v6 <<= 2
            EncVopc(195u, 0u, 128u + 32u),                                          // vcc = 32 <= lane
            EncSop1(36u, 6u, 106u),                                                 // s_and_saveexec_b64 s[6:7], vcc
            EncSopp(8u, 5),                                                         // s_cbranch_execz +5
            EncDs0(13u, 0u), EncDs1(5u, 1u, 0u),                                    // ds_write_b32 [v5], v1
            EncSopp(10u, 0),                                                        // s_barrier
            EncDs0(54u, 0u), EncDs1(6u, 0u, 3u),                                    // ds_read_b32 v3, [v6]
            EncSop2(17u, 126u, 6u, 126u),                                           // s_or_b64 exec, exec, s[6:7]
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 3u, 0u),                 // uav[lane] = v3
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_BarrierBehindExeczHalfMask_64", 64u, false, k_bar, rand_inputs, 1u, 0.0f);
        ok &= h.RunBatchAndCompare("PKT25_BarrierBehindExeczHalfMask_128", 128u, false, k_bar, rand_inputs, 1u, 0.0f);

        // SCC after s_and_saveexec_b64 comes from the new EXEC (ISA 12.3): scc0 must be taken.
        const std::vector<std::uint32_t> k_saveexec = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop1(1u, 3u, 256u + 1u),                                             // v3 = v1
            EncSop1(36u, 2u, 128u),                                                 // s_and_saveexec_b64 s[2:3], 0
            EncSop1(4u, 126u, 2u),                                                  // s_mov_b64 exec, s[2:3]
            EncSopp(4u, 1),                                                         // s_cbranch_scc0 +1
            EncVop1(1u, 3u, 129u),                                                  // v3 = 1 (skipped)
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 3u, 0u),                 // uav[lane] = v3
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_SaveexecSccFromNewExec", 64u, false, k_saveexec, rand_inputs, 1u, 0.0f);

        // Byte addresses 0..124 and 30720..30844 are distinct LDS words (no folding to 30 KiB).
        const std::vector<std::uint32_t> k_lds_far = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(26u, 5u, 0u, 130u),                                             // v5 = lane << 2
            EncVop2(37u, 2u, 1u, 129u),                                             // v2 = v1 + 1
            EncDs0(13u, 0u), EncDs1(5u, 1u, 0u),                                    // ds_write_b32 [v5], v1
            EncDs0(13u, 30720u), EncDs1(5u, 2u, 0u),                                // ds_write_b32 [v5] offset:30720, v2
            EncDs0(54u, 0u), EncDs1(5u, 0u, 3u),                                    // ds_read_b32 v3, [v5]
            EncDs0(54u, 30720u), EncDs1(5u, 0u, 4u),                                // ds_read_b32 v4, [v5] offset:30720
            EncVop2(26u, 28u, 0u, 131u),                                            // v28 = lane << 3
            EncMubuf0(29u, true, false, 0u), EncMubuf1(28u, 3u, 0u),                // uav[lane*8..] = v[3:4]
            EncSopp(1u, 0)
        };
        OracleDispatch lds_32k{};
        lds_32k.lds_blocks = 64u;
        ok &= h.RunBatchAndCompare("PKT25_LdsBeyond30KiB_Wave32", 32u, true, k_lds_far, rand_inputs, 2u, 0.0f,
                                   GpuDiffHarness::NativeCompute::Default, lds_32k);

        // ds_append returns the pre-operation counter to all valid lanes, once per wave.
        const std::vector<std::uint32_t> k_append = {
            EncVop1(1u, 7u, 128u),                                                  // v7 = 0
            EncDs0(13u, 0u), EncDs1(7u, 7u, 0u),                                    // ds_write_b32 [v7], v7 (counter = 0)
            EncSopp(10u, 0),                                                        // s_barrier
            EncSop1(3u, 124u, 128u),                                                // s_mov_b32 m0, 0
            EncDs0(62u, 0u), EncDs1(0u, 0u, 3u),                                    // ds_append v3
            EncDs0(62u, 0u), EncDs1(0u, 0u, 4u),                                    // ds_append v4
            EncVop2(26u, 28u, 0u, 131u),                                            // v28 = lane << 3
            EncMubuf0(29u, true, false, 0u), EncMubuf1(28u, 3u, 0u),                // uav[lane*8..] = v[3:4]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_DsAppend_Wave32", 32u, true, k_append, rand_inputs, 2u, 0.0f);
        ok &= h.RunBatchAndCompare("PKT25_DsAppend_Wave64Bridge", 64u, false, k_append, rand_inputs, 2u, 0.0f);

        // ds_write2_b64 (DATA at OFFSET0*8, DATA2 at OFFSET1*8) and ds_write_b96, read back as 2 x b128.
        const std::vector<std::uint32_t> k_wr = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(26u, 5u, 0u, 128u + 5u),                                        // v5 = lane << 5
            EncVop1(1u, 10u, 256u + 1u), EncVop2(29u, 11u, 1u, 128u + 21u),         // v10 = v1, v11 = v1 ^ 21
            EncVop2(37u, 12u, 1u, 129u), EncVop2(37u, 13u, 1u, 130u),               // v12 = v1 + 1, v13 = v1 + 2
            EncVop2(37u, 14u, 1u, 131u), EncVop2(37u, 15u, 1u, 132u),               // v14 = v1 + 3, v15 = v1 + 4
            EncVop2(37u, 16u, 1u, 133u),                                            // v16 = v1 + 5
            EncVop2(37u, 17u, 1u, 134u),                                            // v17 = v1 + 6
            EncDs0(78u, 0x0300u), EncDs1(5u, 10u, 0u) | (12u << 16),                // ds_write2_b64 [v5], v[10:11], v[12:13] off0:0 off1:3
            EncDs0(222u, 8u), EncDs1(5u, 14u, 0u),                                  // ds_write_b96 [v5] offset:8, v[14:16] (bytes 8..19)
            EncDs0(13u, 20u), EncDs1(5u, 17u, 0u),                                  // ds_write_b32 [v5] offset:20, v17
            EncDs0(255u, 0u), EncDs1(5u, 0u, 20u),                                  // ds_read_b128 v[20:23], [v5]
            EncDs0(255u, 16u), EncDs1(5u, 0u, 24u),                                 // ds_read_b128 v[24:27], [v5] offset:16
            EncVop2(26u, 28u, 0u, 128u + 5u),                                       // v28 = lane << 5
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 20u, 0u),               // uav[+0..15]  = v[20:23]
            EncMubuf0(30u, true, false, 16u), EncMubuf1(28u, 24u, 0u),              // uav[+16..31] = v[24:27]
            EncSopp(1u, 0)
        };
        OracleDispatch lds_1k{};
        lds_1k.lds_blocks = 2u; // 32 lanes x 32 bytes
        ok &= h.RunBatchAndCompare("PKT25_DsWrite2B64AndB96", 32u, true, k_wr, rand_inputs, 8u, 0.0f,
                                   GpuDiffHarness::NativeCompute::Default, lds_1k);

        // Newly translated VALU/SALU opcodes on random data (incl. +-0, +-Inf, NaN, denormals).
        const std::vector<std::uint32_t> k_new = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(37u, 2u, 0u, 129u), EncVop2(27u, 2u, 2u, 128u + 63u),           // v2 = (lane + 1) & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 2u, 0u),                 // v2 = srv[(lane+1)&63]
            EncVop3A0(883u, 3u, 0, 3), EncVop3A1(256u + 1u, 256u + 2u, 256u + 1u),  // v_mad_u32_u16 v3, v1.hi, v2.hi, v1
            EncVop3A0(376u, 4u), EncVop3A1(256u + 1u, 256u + 2u, 256u + 0u),        // v_xor3_b32 v4, v1, v2, v0
            EncVop2(27u, 6u, 2u, 255u), 0x000000FFu,                                // v6 = v2 & 0xFF
            EncVop2(37u, 6u, 6u, 255u), 0xFFFFFF80u,                                // v6 -= 128 (exponent -128..127)
            EncVop3A0(866u, 5u), EncVop3A1(256u + 1u, 256u + 6u, 0u),               // v_ldexp_f32 v5, v1, v6
            EncSop1(3u, 4u, 255u), 0x87654321u, EncSop1(3u, 5u, 255u), 0x0FEDCBA9u, // lane selects
            EncVop3A0(887u, 7u), EncVop3A1(256u + 1u, 4u, 5u),                      // v_permlane16_b32 v7, v1, s4, s5
            EncVop3B0(784u, 8u, 24u), EncVop3A1(256u + 1u, 256u + 2u, 0u),          // v_sub_co_u32 v8, s[24:25], v1, v2
            EncVop3A0(257u, 9u), EncVop3A1(128u, 129u, 24u),                        // v9 = borrow ? 1 : 0
            EncVop2(27u, 12u, 1u, 128u + 63u),                                      // v12 = v1 & 63
            EncVop3A0(769u, 10u), EncVop3A1(256u + 12u, 256u + 1u, 0u),             // v_ashrrev_i64 v[10:11], v12, v[1:2]
            EncVop1(1u, 13u, 256u + 2u), EncVop1(82u, 13u, 256u + 1u),              // v13 = v2; v_cvt_u16_f16 v13, v1
            EncSop2(44u, 14u, 4u, 5u), EncSop2(52u, 15u, 4u, 5u),                   // s14 = absdiff, s15 = pack_hh
            EncSop1(59u, 16u, 4u),                                                  // s[16:17] = bitreplicate(s4)
            EncVop1(1u, 14u, 14u), EncVop1(1u, 15u, 15u), EncVop1(1u, 16u, 16u),    // v14..v16 = s14..s16
            EncVop2(26u, 28u, 0u, 128u + 6u),                                       // v28 = lane << 6
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 3u, 0u),                // uav[+0..15]  = v[3:6]
            EncMubuf0(30u, true, false, 16u), EncMubuf1(28u, 7u, 0u),               // uav[+16..31] = v[7:10]
            EncMubuf0(30u, true, false, 32u), EncMubuf1(28u, 11u, 0u),              // uav[+32..47] = v[11:14]
            EncMubuf0(29u, true, false, 48u), EncMubuf1(28u, 15u, 0u),              // uav[+48..55] = v[15:16]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_NewScalarVectorOpcodes", 64u, false, k_new, rand_inputs, 16u, 0.0f);

        // Scalar opcodes on per-seed random SGPRs (v_readfirstlane), incl. SCC of s_absdiff_i32 and s_not_b64.
        const std::vector<std::uint32_t> k_salu = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(37u, 2u, 0u, 129u), EncVop2(27u, 2u, 2u, 128u + 63u),           // v2 = (lane + 1) & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 2u, 0u),                 // v2 = srv[(lane+1)&63]
            EncVop1(2u, 4u, 256u + 1u), EncVop1(2u, 5u, 256u + 2u),                 // s4 = rfl(v1), s5 = rfl(v2)
            EncSop2(50u, 6u, 5u, 4u), EncSop2(51u, 7u, 5u, 4u),                     // s_pack_ll s6, s_pack_lh s7
            EncSop2(52u, 8u, 5u, 4u), EncSop1(26u, 9u, 4u),                         // s_pack_hh s8, s_sext_i32_i16 s9
            EncSop1(12u, 10u, 4u),                                                  // s_brev_b64 s[10:11], s[4:5]
            EncSop2(44u, 12u, 5u, 4u), EncSop2(10u, 13u, 128u, 129u),               // s12 = absdiff, s13 = SCC
            EncSop1(59u, 14u, 4u),                                                  // s_bitreplicate_b64_b32 s[14:15], s4
            EncSop1(8u, 16u, 4u), EncSop2(10u, 18u, 128u, 129u),                    // s_not_b64 s[16:17], s18 = SCC
            EncVop1(1u, 3u, 6u), EncVop1(1u, 4u, 7u), EncVop1(1u, 5u, 8u), EncVop1(1u, 6u, 9u),
            EncVop1(1u, 7u, 10u), EncVop1(1u, 8u, 11u), EncVop1(1u, 9u, 12u), EncVop1(1u, 10u, 13u),
            EncVop1(1u, 11u, 14u), EncVop1(1u, 12u, 15u), EncVop1(1u, 13u, 16u), EncVop1(1u, 14u, 17u),
            EncVop1(1u, 15u, 18u), EncVop1(1u, 16u, 128u), EncVop1(1u, 17u, 128u), EncVop1(1u, 18u, 128u),
            EncVop2(26u, 28u, 0u, 128u + 6u),                                       // v28 = lane << 6
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 3u, 0u),                // uav[+0..15]  = v[3:6]
            EncMubuf0(30u, true, false, 16u), EncMubuf1(28u, 7u, 0u),               // uav[+16..31] = v[7:10]
            EncMubuf0(30u, true, false, 32u), EncMubuf1(28u, 11u, 0u),              // uav[+32..47] = v[11:14]
            EncMubuf0(30u, true, false, 48u), EncMubuf1(28u, 15u, 0u),              // uav[+48..63] = v[15:18]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_ScalarOpcodesRandom_Wave32", 32u, true, k_salu, rand_inputs, 16u, 0.0f);
        ok &= h.RunBatchAndCompare("PKT25_ScalarOpcodesRandom_Wave64Bridge", 64u, false, k_salu, rand_inputs, 16u, 0.0f);

        // v_subrev_co_u32 with borrow and v_mad_u32_u16 with OPSEL and CLAMP.
        const std::vector<std::uint32_t> k_vcarry = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(37u, 2u, 0u, 129u), EncVop2(27u, 2u, 2u, 128u + 63u),           // v2 = (lane + 1) & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 2u, 0u),                 // v2 = srv[(lane+1)&63]
            EncVop3B0(793u, 3u, 24u), EncVop3A1(256u + 1u, 256u + 2u, 0u),          // v_subrev_co_u32 v3, s[24:25], v1, v2
            EncVop3A0(257u, 4u), EncVop3A1(128u, 129u, 24u),                        // v4 = borrow ? 1 : 0
            EncVop3A0(883u, 5u, 1, 1), EncVop3A1(256u + 1u, 256u + 2u, 256u + 2u),  // v_mad_u32_u16 v5, v1.hi, v2.lo, v2 clamp
            EncVop3A0(883u, 6u, 1, 2), EncVop3A1(256u + 1u, 256u + 2u, 256u + 1u),  // v_mad_u32_u16 v6, v1.lo, v2.hi, v1 clamp
            EncVop2(26u, 28u, 0u, 128u + 4u),                                       // v28 = lane << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 3u, 0u),                // uav[lane*16..] = v[3:6]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_SubrevCoAndMadU32U16Clamp_Wave64", 64u, false, k_vcarry, rand_inputs, 4u, 0.0f);
        ok &= h.RunBatchAndCompare("PKT25_SubrevCoAndMadU32U16Clamp_Wave32", 32u, true, k_vcarry, rand_inputs, 4u, 0.0f);

        // ds_min_i32 / ds_max_i32 (signed, eight lanes per word) and ds_consume once per wave.
        const std::vector<std::uint32_t> k_lds_atom = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(37u, 2u, 0u, 129u), EncVop2(27u, 2u, 2u, 128u + 63u),           // v2 = (lane + 1) & 63
            EncMubuf0(12u, false, true, 0u), EncMubuf1(2u, 2u, 0u),                 // v2 = srv[(lane+1)&63]
            EncVop2(26u, 5u, 0u, 130u),                                             // v5 = lane << 2
            EncDs0(13u, 0u), EncDs1(5u, 1u, 0u),                                    // ds_write_b32 [v5], v1
            EncVop1(1u, 7u, 128u), EncVop1(1u, 8u, 255u), 1000u,                    // v7 = 0, v8 = 1000
            EncDs0(13u, 256u), EncDs1(7u, 8u, 0u),                                  // ds_write_b32 [v7] offset:256, v8
            EncSopp(10u, 0),                                                        // s_barrier
            EncVop2(27u, 9u, 0u, 128u + 7u), EncVop2(26u, 9u, 9u, 130u),            // v9 = (lane & 7) << 2
            EncDs0(5u, 0u), EncDs1(9u, 2u, 0u),                                     // ds_min_i32 [v9], v2
            EncDs0(6u, 32u), EncDs1(9u, 2u, 0u),                                    // ds_max_i32 [v9] offset:32, v2
            EncSop1(3u, 124u, 128u),                                                // s_mov_b32 m0, 0
            EncDs0(61u, 256u), EncDs1(0u, 0u, 10u),                                 // ds_consume v10 offset:256
            EncSopp(10u, 0),                                                        // s_barrier
            EncDs0(54u, 0u), EncDs1(5u, 0u, 11u),                                   // ds_read_b32 v11, [v5]
            EncDs0(54u, 256u), EncDs1(7u, 0u, 12u),                                 // ds_read_b32 v12, [v7] offset:256
            EncVop1(1u, 13u, 128u),                                                 // v13 = 0
            EncVop2(26u, 28u, 0u, 128u + 4u),                                       // v28 = lane << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 10u, 0u),               // uav[lane*16..] = v[10:13]
            EncSopp(1u, 0)
        };
        ok &= h.RunBatchAndCompare("PKT25_DsMinMaxI32AndConsume_Wave32", 32u, true, k_lds_atom, rand_inputs, 4u, 0.0f);
        ok &= h.RunBatchAndCompare("PKT25_DsMinMaxI32AndConsume_Wave64Bridge", 64u, false, k_lds_atom, rand_inputs, 4u, 0.0f);

        // ds_write2st64_b64 (DATA at OFFSET0*512, DATA2 at OFFSET1*512) and ds_read_b96.
        const std::vector<std::uint32_t> k_st64 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[lane]
            EncVop2(26u, 5u, 0u, 128u + 4u),                                        // v5 = lane << 4
            EncVop1(1u, 10u, 256u + 1u), EncVop2(29u, 11u, 1u, 128u + 21u),         // v10 = v1, v11 = v1 ^ 21
            EncVop2(37u, 12u, 1u, 129u), EncVop2(37u, 13u, 1u, 130u),               // v12 = v1 + 1, v13 = v1 + 2
            EncVop2(37u, 14u, 1u, 131u), EncVop2(37u, 15u, 1u, 132u),               // v14 = v1 + 3, v15 = v1 + 4
            EncDs0(77u, 8u), EncDs1(5u, 14u, 0u),                                   // ds_write_b64 [v5] offset:8, v[14:15]
            EncDs0(77u, 520u), EncDs1(5u, 14u, 0u),                                 // ds_write_b64 [v5] offset:520, v[14:15]
            EncDs0(79u, 0x0100u), EncDs1(5u, 10u, 0u) | (12u << 16),                // ds_write2st64_b64 [v5], v[10:11], v[12:13] off1:1
            EncDs0(254u, 0u), EncDs1(5u, 0u, 20u),                                  // ds_read_b96 v[20:22], [v5]
            EncDs0(254u, 512u), EncDs1(5u, 0u, 24u),                                // ds_read_b96 v[24:26], [v5] offset:512
            EncVop1(1u, 23u, 128u), EncVop1(1u, 27u, 128u),                         // v23 = v27 = 0
            EncVop2(26u, 28u, 0u, 128u + 5u),                                       // v28 = lane << 5
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 20u, 0u),               // uav[+0..15]  = v[20:23]
            EncMubuf0(30u, true, false, 16u), EncMubuf1(28u, 24u, 0u),              // uav[+16..31] = v[24:27]
            EncSopp(1u, 0)
        };
        OracleDispatch lds_2blk{};
        lds_2blk.lds_blocks = 2u; // 32 lanes x 16 bytes at stride 0 and 512
        ok &= h.RunBatchAndCompare("PKT25_DsWrite2St64B64AndReadB96", 32u, true, k_st64, rand_inputs, 8u, 0.0f,
                                   GpuDiffHarness::NativeCompute::Default, lds_2blk);
    }

    // PKT-33 (RA P1-12): every gfx10 DPP16 control against the interpreter (RDNA2 ISA, DPP16), in wave32 and wave64.
    for (const std::uint16_t ctrl : {std::uint16_t{0x123u}, std::uint16_t{0x12Fu}, std::uint16_t{0x141u},
                                     std::uint16_t{0x155u}, std::uint16_t{0x15Au}, std::uint16_t{0x167u},
                                     std::uint16_t{0x16Bu}, std::uint16_t{0x1Bu}}) {
        const std::vector<std::uint32_t> k_dpp = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[v0]
            EncVop1(1u, 2u, 0xFAu), EncDpp16W1(1u, ctrl, true),                     // v_mov_b32_dpp v2, v1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),                 // uav[v0] = v2
            EncSopp(1u, 0)};
        char name[64]{};
        std::snprintf(name, sizeof(name), "PKT33_Dpp16_0x%03X_w32", static_cast<unsigned>(ctrl));
        ok &= h.RunBatchAndCompare(name, 32u, true, k_dpp, rand_inputs, 1u, 0.0f);
        std::snprintf(name, sizeof(name), "PKT33_Dpp16_0x%03X_w64", static_cast<unsigned>(ctrl));
        ok &= h.RunBatchAndCompare(name, 64u, false, k_dpp, rand_inputs, 1u, 0.0f);
    }
    // Inactive source lanes (odd lanes off): BOUND_CTRL=1 reads 0, BOUND_CTRL=0 leaves the lane unwritten; an
    // out-of-row source (row_shr:1, lane 0 of each row) the same.
    for (const bool bound : {true, false}) {
        for (const std::uint16_t ctrl : {std::uint16_t{0x121u}, std::uint16_t{0x111u}}) {
            const std::vector<std::uint32_t> k_inactive = {
                EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
                EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
                EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
                EncVop1(1u, 2u, 0xFAu), EncDpp16W1(1u, ctrl, bound),                // v_mov_b32_dpp v2, v1
                EncSop1(4u, 126u, 193u),                                            // exec = -1
                EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
                EncSopp(1u, 0)};
            char name[64]{};
            std::snprintf(name, sizeof(name), "PKT33_Dpp16_0x%03X_inactive_bound%d", static_cast<unsigned>(ctrl), bound ? 1 : 0);
            ok &= h.RunBatchAndCompare(name, 64u, false, k_inactive, rand_inputs, 1u, 0.0f);
        }
    }

    // AUD-42 A42-03 (PKT-42 follow-up): cross-lane reads from INACTIVE source lanes between plain VALU instructions.
    // Only even lanes are active; ds_swizzle_b32 (xor 1), DPP8 (pair swap) and v_permlanex16_b32 read odd lanes. The
    // guest reads the source VGPR of every lane, so the translated read must run outside the EXEC-predicated write
    // and outside a grouped `if (exec)` run.
    {
        std::uint32_t swap_pairs = 0u;
        for (std::uint32_t i = 0u; i < 8u; ++i) swap_pairs |= (i ^ 1u) << (i * 3u);
        const std::vector<std::uint32_t> k_xlane = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[v0]
            EncVop2(27u, 3u, 0u, 129u),                                             // v3 = 1 & v0
            EncVopc(0xD2u, 3u, 128u),                                               // v_cmpx_eq_u32 0, v3 (even lanes)
            EncVop2(37u, 9u, 1u, 135u),                                             // v9 = 7 + v1
            EncDs0(53u, 1055u), EncDs1(1u, 0u, 7u),                                 // ds_swizzle_b32 v7, v1 (xor 1)
            EncVop2(37u, 20u, 7u, 256u + 9u),                                       // v20 = v9 + v7
            EncVop1(1u, 21u, 0xE9u), EncDpp8W1(1u, swap_pairs),                     // v_mov_b32_dpp8 v21, v1 (pair swap)
            EncVop3A0(888u, 22u), EncVop3A1(256u + 1u, 128u, 128u),                 // v22 = v_permlanex16_b32(v1, 0, 0)
            EncVop2(37u, 23u, 22u, 256u + 21u),                                     // v23 = v21 + v22
            EncSop1(4u, 126u, 193u),                                                // exec = -1
            EncVop2(26u, 28u, 0u, 132u),                                            // v28 = lane << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 20u, 0u),               // uav[+0..15] = v[20:23]
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_CrossLaneInactiveSource_w32", 32u, true, k_xlane, rand_inputs, 4u, 0.0f);
        ok &= h.RunBatchAndCompare("AUD42_CrossLaneInactiveSource_w64", 64u, false, k_xlane, rand_inputs, 4u, 0.0f);
    }

    // AUD-42 A42-04 (Hydrogen review, 30.11.2026): cross-lane and wave-wide operations inside guest branches. On the
    // guest a branch (s_cbranch_scc*/vccz/execz) moves the whole wave; inactive lanes stay in the wave as sources.
    {
        // Even lanes active via s_and_saveexec_b32 (sets SCC); s_cbranch_scc0 skips only when no lane is active.
        const std::vector<std::uint32_t> k_scc_xlane = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncVopc(0xC2u, 3u, 128u),                                           // v_cmp_eq_u32 vcc, 0, v3
            EncSop1(60u, 4u, 106u),                                             // s_and_saveexec_b32 s4, vcc_lo
            EncSopp(4u, 2),                                                     // s_cbranch_scc0 +2
            EncDs0(53u, 1055u), EncDs1(1u, 0u, 2u),                             // ds_swizzle_b32 v2, v1 (xor 1)
            EncSop1(3u, 126u, 4u),                                              // s_mov_b32 exec_lo, s4
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_SccBranchFromSaveExecCrossLane_w32", 32u, true, k_scc_xlane, rand_inputs, 1u, 0.0f);

        // s_cbranch_vccz keeps EXEC: s_bcnt1 of exec_lo counts all 32 lanes; s_cbranch_execz with even lanes active:
        // v_readlane from inactive lane 1 and ds_swizzle from odd lanes; the SGPR is visible in every lane.
        const std::vector<std::uint32_t> k_branch_xlane = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncVopc(0xC2u, 3u, 128u),                                           // v_cmp_eq_u32 vcc, 0, v3
            EncSopp(6u, 1),                                                     // s_cbranch_vccz +1
            EncSop1(15u, 5u, 126u),                                             // s_bcnt1_i32_b32 s5, exec_lo
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
            EncSopp(8u, 4),                                                     // s_cbranch_execz +4
            EncVop3A0(864u, 6u), EncVop3A1(256u + 1u, 128u + 1u, 128u),         // v_readlane_b32 s6, v1, 1
            EncDs0(53u, 1055u), EncDs1(1u, 0u, 20u),                            // ds_swizzle_b32 v20, v1 (xor 1)
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncVop1(1u, 21u, 5u),                                               // v21 = s5
            EncVop1(1u, 22u, 6u),                                               // v22 = s6
            EncVop1(1u, 23u, 128u),                                             // v23 = 0
            EncVop2(26u, 28u, 0u, 132u),                                        // v28 = lane << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 20u, 0u),           // uav[+0..15] = v[20:23]
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_ExecBranchCrossLane_w32", 32u, true, k_branch_xlane, rand_inputs, 4u, 0.0f);

        // Lane 0 inactive: v_readfirstlane reads the first EXEC-active lane (lane 1).
        const std::vector<std::uint32_t> k_rfl = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
            EncVopc(0xD5u, 0u, 128u),                                           // v_cmpx_ne_u32 0, v0 (lanes 1..31)
            EncVop1(2u, 8u, 256u + 1u),                                         // v_readfirstlane_b32 s8, v1
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncVop1(1u, 2u, 8u),                                                // v2 = s8
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_ReadFirstLaneInactiveLane0_w32", 32u, true, k_rfl, rand_inputs, 1u, 0.0f);

        // Loop whose EXEC-dependent exit (s_cbranch_execz) is not taken by the wave: odd lanes leave EXEC, the wave
        // keeps looping, ds_swizzle in iteration 2 reads the odd (inactive) lanes.
        const std::vector<std::uint32_t> k_loop_xlane = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncSopk(0u, 6u, 2),                                                 // s_movk_i32 s6, 2
            EncDs0(53u, 1055u), EncDs1(1u, 0u, 2u),                             // loop: ds_swizzle_b32 v2, v1 (xor 1)
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3
            EncSopp(8u, 3),                                                     // s_cbranch_execz +3 (exit)
            EncSopk(15u, 6u, -1),                                               // s_addk_i32 s6, -1
            EncSopk(4u, 6u, 0),                                                 // s_cmpk_lg_i32 s6, 0
            EncSopp(5u, -7),                                                    // s_cbranch_scc1 loop
            EncSop1(3u, 126u, 193u),                                            // exit: exec_lo = -1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_LoopDivergentExitCrossLane_w32", 32u, true, k_loop_xlane, rand_inputs, 1u, 0.0f);
    }

    // AUD-42 A42-05 (Hydrogen review 2): masks copied into SGPRs and compared there, s_not on EXEC, and the guest
    // EXEC of a group smaller than a wave.
    {
        constexpr auto EncSopc = [](std::uint32_t op, std::uint32_t s1, std::uint32_t s0) constexpr {
            return (0x17Eu << 23) | ((op & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
        };
        // Even lanes active, s4 = exec_lo, s_cmp_eq_u32 s4, 0 is false for the wave; the block flips EXEC to the
        // odd lanes and v_readfirstlane must read lane 1.
        const std::vector<std::uint32_t> k_mc = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
            EncSop1(3u, 4u, 126u),                                              // s_mov_b32 s4, exec_lo
            EncSopc(6u, 128u, 4u),                                              // s_cmp_eq_u32 s4, 0
            EncSopp(5u, 4),                                                     // s_cbranch_scc1 +4
            EncSop2(20u, 126u, 126u, 193u),                                     // s_andn2_b32 exec_lo, -1, exec_lo
            EncSopp(8u, 2),                                                     // s_cbranch_execz +2
            EncVop1(2u, 8u, 256u + 1u),                                         // v_readfirstlane_b32 s8, v1
            EncVop1(1u, 2u, 8u),                                                // v2 = s8
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_MaskCopySccDivergesBallot_w32", 32u, true, k_mc, rand_inputs, 1u, 0.0f);

        // s_not_b32 exec_lo turns even into odd lanes; SCC = 1 for the wave; ds_swizzle reads the even lanes.
        const std::vector<std::uint32_t> k_not_exec = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),             // v1 = srv[v0]
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
            EncSop1(7u, 126u, 126u),                                            // s_not_b32 exec_lo, exec_lo
            EncSopp(4u, 2),                                                     // s_cbranch_scc0 +2
            EncDs0(53u, 1055u), EncDs1(1u, 0u, 2u),                             // ds_swizzle_b32 v2, v1 (xor 1)
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_NotExecSccDivergesBallot_w32", 32u, true, k_not_exec, rand_inputs, 1u, 0.0f);

        // 8 threads: the guest EXEC is 0xFF, so s_cmp_eq_u32 exec_lo, -1 is false.
        const std::vector<std::uint32_t> k_nt8 = {
            EncSopc(6u, 193u, 126u),                                            // s_cmp_eq_u32 exec_lo, -1
            EncSop2(10u, 5u, 128u, 129u),                                       // s_cselect_b32 s5, 1, 0
            EncVop1(1u, 2u, 5u),                                                // v2 = s5
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_SmallGroupCmpExecAllOnes_nt8", 8u, true, k_nt8, rand_inputs, 1u, 0.0f);

        // AUD-42 A42-06 (Hydrogen review 3): the mask analysis must not depend on program order, and a scalar in an
        // SGPR that holds a mask elsewhere must keep its value.
        // Mask copy that reaches its reader only over the loop back edge: iteration 2 counts 16 lanes.
        const std::vector<std::uint32_t> k_backedge = {
            EncSopk(0u, 4u, 0),                                                 // s_movk_i32 s4, 0
            EncSopk(0u, 6u, 2),                                                 // s_movk_i32 s6, 2
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncSop1(15u, 5u, 4u),                                               // loop: s_bcnt1_i32_b32 s5, s4
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
            EncSop1(3u, 4u, 126u),                                              // s_mov_b32 s4, exec_lo
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncSopk(15u, 6u, -1),                                               // s_addk_i32 s6, -1
            EncSopk(5u, 6u, 0),                                                 // s_cmpk_gt_i32 s6, 0
            EncSopp(5u, -7),                                                    // s_cbranch_scc1 loop
            EncVop1(1u, 2u, 5u),                                                // v2 = s5
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_MaskCopyLoopBackEdge_w32", 32u, true, k_backedge, rand_inputs, 1u, 0.0f);

        // A branch not taken writes a mask into s4; the other path compares the scalar s4 = 1 with 1 (false).
        const std::vector<std::uint32_t> k_sibling = {
            EncSopk(0u, 4u, 1),                                                 // s_movk_i32 s4, 1
            EncSopc(6u, 128u, 4u),                                              // s_cmp_eq_u32 s4, 0
            EncSopp(4u, 2),                                                     // s_cbranch_scc0 +2 (else)
            EncSop1(3u, 4u, 126u),                                              // then: s_mov_b32 s4, exec_lo
            EncSopp(2u, 2),                                                     // s_branch +2 (merge)
            EncSopc(8u, 129u, 4u),                                              // else: s_cmp_gt_u32 s4, 1
            EncSop2(10u, 5u, 128u, 129u),                                       // s_cselect_b32 s5, 1, 0
            EncVop1(1u, 2u, 5u),                                                // merge: v2 = s5
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_SiblingMaskCorruptsScalar_w32", 32u, true, k_sibling, rand_inputs, 1u, 0.0f);

        // XOR swap of the scalar s4 = 2 with the mask s5 = exec_lo: afterwards s5 == 2.
        const std::vector<std::uint32_t> k_xorswap = {
            EncSopk(0u, 4u, 2),                                                 // s_movk_i32 s4, 2
            EncSop1(3u, 5u, 126u),                                              // s_mov_b32 s5, exec_lo
            EncSop2(18u, 4u, 5u, 4u),                                           // s_xor_b32 s4, s4, s5
            EncSop2(18u, 5u, 5u, 4u),                                           // s_xor_b32 s5, s4, s5
            EncSop2(18u, 4u, 5u, 4u),                                           // s_xor_b32 s4, s4, s5
            EncSopc(6u, 130u, 5u),                                              // s_cmp_eq_u32 s5, 2
            EncSop2(10u, 6u, 128u, 129u),                                       // s_cselect_b32 s6, 1, 0
            EncVop1(1u, 2u, 6u),                                                // v2 = s6
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_XorSwapMaskTaintsScalar_w32", 32u, true, k_xorswap, rand_inputs, 1u, 0.0f);

        // s_cmpk_lg_u32 only reads s4: the mask copy in s4 must still count 16 lanes afterwards.
        const std::vector<std::uint32_t> k_cmpk = {
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
            EncSop1(3u, 4u, 126u),                                              // s_mov_b32 s4, exec_lo
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncSopk(10u, 4u, 0),                                                // s_cmpk_lg_u32 s4, 0
            EncSop1(15u, 5u, 4u),                                               // s_bcnt1_i32_b32 s5, s4
            EncVop1(1u, 2u, 5u),                                                // v2 = s5
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_CmpkClearsMaskFlag_w32", 32u, true, k_cmpk, rand_inputs, 1u, 0.0f);

        // AUD-42 A42-07 (Hydrogen review 4): compilers keep scalars in vcc_lo/vcc_hi; s_bitcmp1 tests the scalar's bit.
        const std::vector<std::uint32_t> k_vcc_scalar = {
            EncSop1(3u, 106u, 129u),                                            // s_mov_b32 vcc_lo, 1
            EncSopc(13u, 134u, 106u),                                           // s_bitcmp1_b32 vcc_lo, 6
            EncSop2(10u, 5u, 128u, 129u),                                       // s_cselect_b32 s5, 1, 0
            EncSop1(15u, 6u, 106u),                                             // s_bcnt1_i32_b32 s6, vcc_lo
            EncVop1(1u, 20u, 5u),                                               // v20 = s5
            EncVop1(1u, 21u, 6u),                                               // v21 = s6
            EncVop1(1u, 22u, 128u), EncVop1(1u, 23u, 128u),                     // v22 = v23 = 0
            EncVop2(26u, 28u, 0u, 132u),                                        // v28 = lane << 4
            EncMubuf0(30u, true, false, 0u), EncMubuf1(28u, 20u, 0u),           // uav[+0..15] = v[20:23]
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_VccScalarNotMask_w32", 32u, true, k_vcc_scalar, rand_inputs, 4u, 0.0f);

        // Hydrogen review 5: s_setreg_imm32_b32 hwreg(MODE, 2, 2) writes the MODE register, not s0.
        const std::vector<std::uint32_t> k_setreg = {
            EncVop2(27u, 3u, 0u, 129u),                                         // v3 = 1 & v0
            EncVopc(0xD2u, 3u, 128u),                                           // v_cmpx_eq_u32 0, v3 (even lanes)
            EncSop1(3u, 0u, 126u),                                              // s_mov_b32 s0, exec_lo
            EncSop1(3u, 126u, 193u),                                            // exec_lo = -1
            EncSopk(21u, 0u, 0x0881), 0u,                                       // s_setreg_imm32_b32 hwreg(MODE, 2, 2), 0
            EncSop1(15u, 5u, 0u),                                               // s_bcnt1_i32_b32 s5, s0
            EncVop1(1u, 2u, 5u),                                                // v2 = s5
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),             // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("AUD42_SetregImmKeepsS0Mask_w32", 32u, true, k_setreg, rand_inputs, 1u, 0.0f);
    }

    // PKT-33 (RA S-07): binary16 conversion, nearest even (v_cvt_f16_f32) and toward zero (v_cvt_pkrtz_f16_f32), on
    // ties between neighbouring binary16 values and around the overflow threshold.
    {
        const auto half_to_float = [](std::uint32_t h) {
            const std::uint32_t sign = (h & 0x8000u) << 16, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
            float v = 0.0f;
            if (exp == 0u) v = std::ldexp(static_cast<float>(man), -24);
            else v = std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(exp) - 25);
            std::uint32_t b = 0u;
            std::memcpy(&b, &v, 4u);
            return b | sign;
        };
        std::vector<std::vector<std::uint32_t>> f16_inputs(16u, std::vector<std::uint32_t>(80u, 0u));
        for (auto& seed : f16_inputs) {
            for (std::size_t i = 0u; i < seed.size(); ++i) {
                const std::uint32_t h0 = rng() % 0x7BFFu;
                float a = 0.0f, b = 0.0f;
                const std::uint32_t ba = half_to_float(h0), bb = half_to_float(h0 + 1u);
                std::memcpy(&a, &ba, 4u);
                std::memcpy(&b, &bb, 4u);
                float v = (i % 3u == 0u) ? 0.5f * (a + b) : (i % 3u == 1u) ? a + (b - a) * 0.25f : a;
                if ((rng() & 1u) != 0u) v = -v;
                std::memcpy(&seed[i], &v, 4u);
            }
            seed[0] = F32Bits(65520.0f);
            seed[1] = F32Bits(-65520.0f);
            seed[2] = F32Bits(65519.0f);
            seed[3] = F32Bits(1.0e9f);
            seed[4] = 0x7F800000u;
        }
        const std::vector<std::uint32_t> k_f16 = {
            EncMubuf0(12u, false, true, 0u), EncMubuf1(0u, 1u, 0u),                 // v1 = srv[v0]
            EncVop1(10u, 2u, 257u),                                                 // v_cvt_f16_f32 v2, v1
            EncVop2(47u, 3u, 1u, 257u),                                             // v_cvt_pkrtz_f16_f32 v3, v1, v1
            EncVop2(27u, 2u, 2u, 255u), 0x0000FFFFu,                                // v2 &= 0xFFFF
            EncVop2(27u, 3u, 3u, 255u), 0xFFFF0000u,                                // v3 &= 0xFFFF0000
            EncVop2(28u, 2u, 3u, 258u),                                             // v2 |= v3
            EncMubuf0(28u, false, true, 0u), EncMubuf1(0u, 2u, 0u),                 // uav[v0] = v2
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("PKT33_F16NearestEvenAndTowardZero", 64u, false, k_f16, f16_inputs, 1u, 0.0f);
    }

    // PKT-33 (RA P0-03): byte and short stores of neighbouring lanes into the same dwords keep each other's bytes.
    {
        const std::vector<std::uint32_t> k_bytes = {
            EncVop2(27u, 2u, 0u, 255u), 0x000000FFu,                                // v2 = v0 & 0xFF
            EncVop2(26u, 4u, 0u, 129u),                                             // v4 = v0 << 1
            EncMubuf0(24u, true, false, 0u), EncMubuf1(0u, 2u, 0u),                 // buffer_store_byte v2, v0 offen
            EncVop2(29u, 5u, 2u, 255u), 0x0000A500u,                                // v5 = v2 ^ 0xA500
            EncMubuf0(26u, true, false, 128u), EncMubuf1(4u, 5u, 0u),               // buffer_store_short v5, v4 offen +128
            EncSopp(1u, 0)};
        ok &= h.RunBatchAndCompare("PKT33_ByteAndShortStoresKeepNeighbours", 64u, false, k_bytes, rand_inputs, 1u, 0.0f);
    }
    return ok;
}

} // namespace xsx::shader
