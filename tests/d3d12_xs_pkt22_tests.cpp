#include "d3d12_xs_pkt22_tests.h"

#include "common/telemetry.h"
#include "shader/dxbc_container.h"
#include "shader/dxc_compiler.h"
#include "shader/shader_cache.h"
#include "shader/shader_recompiler.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"
#include "shims/xmem/zen_isa_patcher.h"

#include <d3d12.h>
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

extern "C" HRESULT WINAPI D3D12XboxCreateDevice(void*, const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**);

namespace xsx::shader {

namespace {

template <typename T>
T Vtbl(void* obj, std::size_t byte_off) noexcept {
    auto** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vtbl[byte_off / sizeof(void*)]);
}

constexpr std::uint32_t EncSopk(std::uint32_t op, std::uint32_t sd, std::int16_t simm) {
    return (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sd & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncSopp(std::uint32_t op, std::int16_t simm) {
    return (0x17Fu << 23) | ((op & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncVop2(std::uint32_t op, std::uint32_t vd, std::uint32_t vs1, std::uint32_t s0) {
    return ((op & 0x3Fu) << 25) | ((vd & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
constexpr std::uint32_t EncMubuf0(std::uint32_t op, bool offen, std::uint16_t off) {
    return (0x38u << 26) | ((op & 0x7Fu) << 18) | (offen ? (1u << 12) : 0u) | (off & 0xFFFu);
}
constexpr std::uint32_t EncMubuf1(std::uint8_t vaddr, std::uint8_t vdata, std::uint8_t srsrc_div4) {
    return (128u << 24) | (static_cast<std::uint32_t>(srsrc_div4 & 0x1Fu) << 16) |
           (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
}

std::vector<std::uint32_t> BuildSimpleComputeIsa(std::int16_t addend) {
    return {
        EncSopk(0u, 0u, addend),              // s_movk_i32 s0, addend
        EncVop2(26u, 3u, 0u, 130u),           // v_lshlrev_b32 v3, 2, v0 (v3 = dtid.x * 4)
        EncVop2(37u, 4u, 0u, 0u),             // v_add_nc_u32 v4, s0, v0
        EncMubuf0(28u, true, 0u),             // buffer_store_dword v4, v3, uav0
        EncMubuf1(3u, 4u, 0u),
        EncSopp(1u, 0)                        // s_endpgm
    };
}

// ---------------------------------------------------------------------------
// 1. In-RAM CLZERO / MONITORX / MWAITX Patch-Verifikation (100.000 Iterationen)
// ---------------------------------------------------------------------------
bool TestInRamClzeroAndZenPatch() {
    void* exec_mem = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    if (!exec_mem) return false;

    // Synthetisiert exakt die zwei heissen RAGE-Schleifenmuster aus game_scarlett_master.exe
    // (RVA 0x4E8AA70 Pattern A: clzero; add rax, 0x40 und RVA 0x4E8AB53 Pattern B: add r10, 0x40; clzero)
    // sowie MONITORX (31 C9 31 D2 0F 01 FA) und MWAITX (B9 02 00 00 00 31 C0 0F 01 FB).
    // Funktion fn(uint8_t* buf_rcx, uint64_t num_lines_rdx) -> uint64_t (gibt Endadresse zurueck):
    //   Nullt die erste Haelfte der Cachelines mit Pattern A und die zweite Haelfte mit Pattern B!
    const std::uint8_t code_template[] = {
        // Prolog: rcx = buf, rdx = count_lines (gerade Zahl >= 2)
        0x48, 0x89, 0xC8,                         // 0x00: mov rax, rcx
        0x48, 0x89, 0xD1,                         // 0x03: mov rcx, rdx
        0x48, 0xD1, 0xE9,                         // 0x06: shr rcx, 1
        0x48, 0xC1, 0xE1, 0x06,                   // 0x09: shl rcx, 6 (half_bytes)
        0x4C, 0x8D, 0x14, 0x08,                   // 0x0D: lea r10, [rax + rcx] (mid)
        0x4D, 0x8D, 0x1C, 0x0A,                   // 0x11: lea r11, [r10 + rcx] (end)
        // Loop 1 (Pattern A @ 0x15): 0F 01 FC 48 83 C0 40; 4C 39 D0; 72 F4
        0x0F, 0x01, 0xFC,                         // 0x15: clzero
        0x48, 0x83, 0xC0, 0x40,                   // 0x18: add rax, 0x40
        0x4C, 0x39, 0xD0,                         // 0x1C: cmp rax, r10
        0x72, 0xF4,                               // 0x1F: jb 0x15 (-12)
        // Loop 2 (Pattern B @ 0x24): 4C 89 D0; 49 83 C2 40; 0F 01 FC; 4D 39 DA; 72 F1
        0x4C, 0x89, 0xD0,                         // 0x21: mov rax, r10
        0x49, 0x83, 0xC2, 0x40,                   // 0x24: add r10, 0x40
        0x0F, 0x01, 0xFC,                         // 0x28: clzero
        0x4D, 0x39, 0xDA,                         // 0x2B: cmp r10, r11
        0x72, 0xF1,                               // 0x2E: jb 0x21 (-15)
        // MONITORX + MWAITX Sequenz (wie @ 0x4FB0BD7 / 0x4FB0C00)
        0x4D, 0x89, 0xD0,                         // 0x30: mov r8, r10 (rette Endadresse in r8)
        0x31, 0xC9, 0x31, 0xD2,                   // 0x33: xor ecx, ecx; xor edx, edx
        0x0F, 0x01, 0xFA,                         // 0x37: monitorx
        0xB9, 0x02, 0x00, 0x00, 0x00, 0x31, 0xC0, // 0x3A: mov ecx, 2; xor eax, eax
        0x0F, 0x01, 0xFB,                         // 0x41: mwaitx
        0x4C, 0x89, 0xC0,                         // 0x44: mov rax, r8
        0xC3                                      // 0x47: ret
    };

    auto* fn_bytes = static_cast<std::uint8_t*>(exec_mem);
    std::memcpy(fn_bytes, code_template, sizeof(code_template));
    DWORD old_prot = 0u;
    (void)VirtualProtect(exec_mem, 4096u, PAGE_EXECUTE_READ, &old_prot);

    const std::uint64_t veh_clz_before = xsx::GlobalTelemetry().veh_clzero.load(std::memory_order_relaxed);
    const std::uint64_t veh_mon_before = xsx::GlobalTelemetry().veh_monitorx.load(std::memory_order_relaxed);
    const std::uint64_t veh_mw_before = xsx::GlobalTelemetry().veh_mwaitx.load(std::memory_order_relaxed);

    const xsx::mem::ZenIsaPatchStats pst =
        xsx::mem::PatchZen2IsaSequenceInRamRegion(fn_bytes, sizeof(code_template), true);
    if (pst.clzero_sites != 2u || pst.monitorx_sites != 1u || pst.mwaitx_sites != 1u || !pst.trampoline_page) {
        std::fprintf(stderr, "[FAIL] PKT-22 ZenIsaPatcher unexpected match counts: clz=%u mon=%u mw=%u\n",
                     pst.clzero_sites, pst.monitorx_sites, pst.mwaitx_sites);
        if (pst.trampoline_page) VirtualFree(pst.trampoline_page, 0u, MEM_RELEASE);
        VirtualFree(exec_mem, 0u, MEM_RELEASE);
        return false;
    }

    // Alloziere 64-Byte-ausgerichteten Testpuffer mit Guard-Bytes davor und dahinter:
    // 10 Cachelines a 64 B = 640 B, mal 10.000 Durchlaeufe = 100.000 gepatchte CLZERO-Ausfuehrungen!
    alignas(64) std::uint8_t arena[64u * 12u]{};
    using PatchedZeroFn = std::uint64_t (*)(std::uint8_t*, std::uint64_t);
    auto fn = reinterpret_cast<PatchedZeroFn>(fn_bytes);

    bool mem_ok = true;
    for (int iter = 0; iter < 10000; ++iter) {
        std::memset(arena, 0xA5, sizeof(arena));
        // Unausgerichteter Offset (+19 Bytes innerhalb der 1. Ziel-Cacheline arena+64),
        // da Hardware-CLZERO [rax & ~63] nullt!
        std::uint8_t* target = arena + 64u;
        const std::uint64_t end_ret = fn(target + 19u, 10ULL);
        if (end_ret != reinterpret_cast<std::uint64_t>(target + 19u + 640u)) {
            mem_ok = false;
            break;
        }
        if (iter == 9999) {
            for (std::size_t b = 0u; b < 64u; ++b) {
                if (arena[b] != 0xA5u || arena[64u * 11u + b] != 0xA5u) mem_ok = false;
            }
            for (std::size_t b = 64u; b < 64u * 11u; ++b) {
                if (arena[b] != 0x00u) mem_ok = false;
            }
        }
    }

    const std::uint64_t veh_clz_delta = xsx::GlobalTelemetry().veh_clzero.load(std::memory_order_relaxed) - veh_clz_before;
    const std::uint64_t veh_mon_delta = xsx::GlobalTelemetry().veh_monitorx.load(std::memory_order_relaxed) - veh_mon_before;
    const std::uint64_t veh_mw_delta = xsx::GlobalTelemetry().veh_mwaitx.load(std::memory_order_relaxed) - veh_mw_before;

    VirtualFree(pst.trampoline_page, 0u, MEM_RELEASE);
    VirtualFree(exec_mem, 0u, MEM_RELEASE);

    if (!mem_ok || veh_clz_delta != 0ULL || veh_mon_delta != 0ULL || veh_mw_delta != 0ULL) {
        std::fprintf(stderr, "[FAIL] PKT-22 In-RAM CLZERO execution check failed (mem_ok=%d veh_delta=%llu/%llu/%llu)\n",
                     mem_ok ? 1 : 0,
                     static_cast<unsigned long long>(veh_clz_delta),
                     static_cast<unsigned long long>(veh_mon_delta),
                     static_cast<unsigned long long>(veh_mw_delta));
        return false;
    }

    std::printf("[PASS] PKT-22 In-RAM CLZERO/MONITORX/MWAITX patch verified (100,000 CLZERO execs, 0 guard corruptions, 0 VEH traps)\n");
    return true;
}

// ---------------------------------------------------------------------------
// 2. Compiler-Fingerprint-Invalidierung + Single-Flight + ThreadLocalDxcCompiler
// ---------------------------------------------------------------------------
bool TestCompilerFingerprintAndSingleFlight(const std::filesystem::path& cache_dir) {
    std::error_code ec;
    std::filesystem::remove_all(cache_dir, ec);
    SetCompilerFingerprintSaltForTesting(0ULL);

    const auto isa = BuildSimpleComputeIsa(77);
    ShaderRecompiler rec1;
    rec1.Initialize(cache_dir, 6u);
    const auto r1 = rec1.Recompile(isa.data(), isa.size() * sizeof(std::uint32_t), ShaderStage::Compute);
    if (!r1.success || r1.dxil_bytecode.empty()) return false;

    // Gleicher Fingerprint -> Disk-Hit
    ShaderRecompiler rec2;
    rec2.Initialize(cache_dir, 6u);
    const auto r2 = rec2.Recompile(isa.data(), isa.size() * sizeof(std::uint32_t), ShaderStage::Compute);
    if (!r2.success || !r2.from_cache || rec2.Cache().GetStats().disk_hits != 1u) {
        std::fprintf(stderr, "[FAIL] PKT-22 expected disk_hits=1 with unchanged compiler fingerprint\n");
        return false;
    }

    // Geaenderter Compiler-Fingerprint -> alter Cache-Schluessel darf NICHT treffen!
    SetCompilerFingerprintSaltForTesting(0xCAFEBABE12345678ULL);
    ShaderRecompiler rec3;
    rec3.Initialize(cache_dir, 6u);
    const auto r3 = rec3.Recompile(isa.data(), isa.size() * sizeof(std::uint32_t), ShaderStage::Compute);
    const auto st3 = rec3.Cache().GetStats();
    SetCompilerFingerprintSaltForTesting(0ULL);
    if (!r3.success || r3.from_cache || st3.disk_hits != 0u || r3.cache_key_hex == r1.cache_key_hex) {
        std::fprintf(stderr, "[FAIL] PKT-22 compiler fingerprint change did not invalidate .dxilc!\n");
        return false;
    }

    // Paralleler Single-Flight- & ThreadLocalDxcCompiler-Test:
    // 6 Threads kompilieren gleichzeitig denselben kalten Shader + 18 weitere Shader -> <= 6 neue DXC-Instanzen!
    std::filesystem::remove_all(cache_dir, ec);
    ShaderRecompiler shared_rec;
    shared_rec.Initialize(cache_dir, 6u);

    const std::uint64_t dxc_inst_before = ThreadLocalDxcCompiler::GetCompilerInstancesCreated();
    const auto shared_cold_isa = BuildSimpleComputeIsa(313);
    std::atomic<bool> start_gun{false};
    std::atomic<int> ready_threads{0};
    std::atomic<int> failures{0};

    std::vector<std::thread> threads;
    constexpr int kThreads = 6;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t]() {
            ready_threads.fetch_add(1, std::memory_order_acq_rel);
            while (!start_gun.load(std::memory_order_acquire)) {
                YieldProcessor();
            }
            const auto rc = shared_rec.Recompile(
                shared_cold_isa.data(), shared_cold_isa.size() * sizeof(std::uint32_t), ShaderStage::Compute);
            if (!rc.success || rc.dxil_bytecode.empty()) {
                failures.fetch_add(1, std::memory_order_relaxed);
            }
            for (int j = 0; j < 3; ++j) {
                const auto uniq = BuildSimpleComputeIsa(static_cast<std::int16_t>(400 + t * 10 + j));
                const auto ru = shared_rec.Recompile(uniq.data(), uniq.size() * sizeof(std::uint32_t), ShaderStage::Compute);
                if (!ru.success || ru.dxil_bytecode.empty()) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    while (ready_threads.load(std::memory_order_acquire) < kThreads) {
        YieldProcessor();
    }
    start_gun.store(true, std::memory_order_release);
    for (auto& th : threads) th.join();

    const std::uint64_t dxc_inst_delta = ThreadLocalDxcCompiler::GetCompilerInstancesCreated() - dxc_inst_before;
    const auto rtel = shared_rec.GetTelemetry();
    std::filesystem::remove_all(cache_dir, ec);

    // 1 geteilter Shader + 18 eindeutige Shader = exakt 19 DXC-Compiles statt 24!
    if (failures.load() != 0 || rtel.dxc_compiles != 19ULL || dxc_inst_delta > static_cast<std::uint64_t>(kThreads)) {
        std::fprintf(stderr,
                     "[FAIL] PKT-22 Single-Flight / ThreadLocalDXC mismatch: fails=%d compiles=%llu (want 19) new_dxc_inst=%llu\n",
                     failures.load(),
                     static_cast<unsigned long long>(rtel.dxc_compiles),
                     static_cast<unsigned long long>(dxc_inst_delta));
        return false;
    }

    std::printf("[PASS] PKT-22 Compiler fingerprint invalidation, Single-Flight (19/24 compiles, sf_hits=%llu) & ThreadLocalDXC (%llu insts) verified\n",
                static_cast<unsigned long long>(rtel.single_flight_hits),
                static_cast<unsigned long long>(dxc_inst_delta));
    return true;
}

// ---------------------------------------------------------------------------
// 3. AsyncPsoCompilerPool Multithreaded Stress + ID3D12PipelineLibrary1 (.plib) Reload & Corrupt Recovery
// ---------------------------------------------------------------------------
bool CreateMeshCacheFixtures(void* device, ID3D12RootSignature* root,
                             const std::vector<std::vector<std::uint8_t>>& shaders) {
    for (std::size_t i = 0; i < shaders.size(); ++i) {
        struct alignas(void*) Stream {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE root_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
            ID3D12RootSignature* root;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE mesh_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
            D3D12_SHADER_BYTECODE mesh;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE topology_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY;
            D3D12_PRIMITIVE_TOPOLOGY_TYPE topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
        } stream{};
        stream.root = root;
        stream.mesh = {shaders[i].data(), shaders[i].size()};
        D3D12_PIPELINE_STATE_STREAM_DESC desc{i == 0 ? offsetof(Stream, topology_type) : sizeof(Stream), &stream};
        using CreateStream = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
        void* pso = nullptr;
        if (FAILED(Vtbl<CreateStream>(device, 0x2b0)(device, &desc, xsx::d3d::kIidID3D12PipelineState, &pso)) || !pso)
            return false;
        Vtbl<ULONG(WINAPI*)(void*)>(pso, 0x10)(pso);
    }
    return true;
}

bool TestAsyncPsoPoolAndPipelineLibrary(const std::filesystem::path& cache_dir) {
    std::error_code ec;
    std::filesystem::remove_all(cache_dir, ec);
    SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", cache_dir.c_str());

    constexpr int kNumPsos = 16;
    std::vector<std::vector<std::uint8_t>> mesh_shaders;
    std::vector<std::vector<std::uint32_t>> cs_blobs(kNumPsos);
    for (int i = 0; i < kNumPsos; ++i) {
        cs_blobs[i] = BuildSimpleComputeIsa(static_cast<std::int16_t>(1000 + i));
    }

    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    using RelFn = ULONG(WINAPI*)(void*);
    using CreateComputePsoFn = HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**);
    using SetPsoFn = void(WINAPI*)(void*, void*);
    using SetCRsFn = void(WINAPI*)(void*, ID3D12RootSignature*);
    using SetCUavFn = void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    using DispatchFn = void(WINAPI*)(void*, UINT, UINT, UINT);
    using BarrierFn = void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    using CopyBufFn = void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64);
    using CloseFn = HRESULT(WINAPI*)(void*);
    using ExecFn = void(WINAPI*)(void*, UINT, void* const*);
    using SigFn = HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64);

    // --- Durchlauf A: Kalter Aufbau ueber 4 Producer-Threads im Force-Async-Modus + .plib-Persistenz ---
    {
        xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.version = 0x20004u;
        void* dev = nullptr;
        if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
        xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
        Vtbl<QiFn>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
        diag->SetForceAsyncPsoMode(true);
        ID3D12Device* nat_dev = diag->GetNativeDevice();

        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor = {0, 0};
        D3D12_ROOT_SIGNATURE_DESC rs_d{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto p_ser = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**)>(
            GetProcAddress(h_d3d12, "D3D12SerializeRootSignature"));
        ID3DBlob* rs_blob = nullptr;
        p_ser(&rs_d, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr);
        ID3D12RootSignature* rs = nullptr;
        nat_dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs));
        rs_blob->Release();

        std::vector<void*> psos(kNumPsos, nullptr);
        std::atomic<int> create_errs{0};
        for (int batch = 0; batch < 2; ++batch) {
            std::vector<std::thread> producers;
            for (int t = 0; t < 4; ++t) {
                producers.emplace_back([&, t, batch]() {
                    for (int i = batch * (kNumPsos / 2) + t; i < (batch + 1) * (kNumPsos / 2); i += 4) {
                        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                        cd.pRootSignature = rs;
                        cd.CS = {cs_blobs[i].data(), cs_blobs[i].size() * sizeof(std::uint32_t)};
                        if (FAILED(Vtbl<CreateComputePsoFn>(dev, 0x58)(dev, &cd, xsx::d3d::kIidID3D12PipelineState, &psos[i])) || !psos[i]) {
                            create_errs.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                });
            }
            for (auto& th : producers) th.join();
            diag->WaitForAsyncPsoIdle();
            if (!diag->FlushPipelineLibrary()) return false;
        }

        // Fuehre PSO #15 auf der GPU aus und pruefe Ergebnis (1015 + dtid.x)
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
        void* q = nullptr;
        void* alloc = nullptr;
        void* cl = nullptr;
        Vtbl<CreateQFn>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &q);
        Vtbl<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc);
        Vtbl<CreateClFn>(dev, 0x60)(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    static_cast<ID3D12CommandAllocator*>(alloc), nullptr,
                                    xsx::d3d::kIidID3D12GraphicsCommandList, &cl);

        D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
        D3D12_RESOURCE_DESC bdesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        D3D12_RESOURCE_DESC rdesc = bdesc;
        rdesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        ID3D12Resource* uav = nullptr;
        ID3D12Resource* rb = nullptr;
        nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &bdesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&uav));
        nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rdesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

        Vtbl<SetPsoFn>(cl, 0xC8)(cl, psos[15]);
        Vtbl<SetCRsFn>(cl, 0x108)(cl, rs);
        Vtbl<SetCUavFn>(cl, 0x168)(cl, 0u, uav->GetGPUVirtualAddress());
        Vtbl<DispatchFn>(cl, 0x70)(cl, 4u, 1u, 1u);
        D3D12_RESOURCE_BARRIER bar{};
        bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        bar.Transition = {uav, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
        Vtbl<BarrierFn>(cl, 0xD0)(cl, 1u, &bar);
        Vtbl<CopyBufFn>(cl, 0x78)(cl, rb, 0ULL, uav, 0ULL, 16ULL);
        Vtbl<CloseFn>(cl, 0x48)(cl);
        void* lists[1] = {cl};
        Vtbl<ExecFn>(q, 0x50)(q, 1u, lists);

        ID3D12Fence* fence = nullptr;
        nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
        Vtbl<SigFn>(q, 0x70)(q, fence, 1ULL);
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence->GetCompletedValue() < 1ULL) {
            fence->SetEventOnCompletion(1ULL, ev);
            WaitForSingleObject(ev, 5000u);
        }
        CloseHandle(ev);
        fence->Release();

        std::uint32_t out[4]{};
        void* mapped = nullptr;
        if (SUCCEEDED(rb->Map(0, nullptr, &mapped)) && mapped) {
            std::memcpy(out, mapped, sizeof(out));
            rb->Unmap(0, nullptr);
        }

        diag->SetForceAsyncPsoMode(false);
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 mesh_options{};
        if (SUCCEEDED(nat_dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &mesh_options, sizeof(mesh_options))) &&
            mesh_options.MeshShaderTier >= D3D12_MESH_SHADER_TIER_1) {
            for (const bool line : {true, false}) {
                std::string source = "struct V{float4 p:SV_Position;}; [numthreads(1,1,1)] [outputtopology(\"";
                source += line ? "line\")] void Main(out vertices V v[2],out indices uint2 e[1]){SetMeshOutputCounts(2,1);"
                               : "triangle\")] void Main(out vertices V v[3],out indices uint3 e[1]){SetMeshOutputCounts(3,1);";
                source += "v[0].p=float4(0,0,0,1);v[1].p=float4(1,0,0,1);";
                source += line ? "e[0]=uint2(0,1);}" : "v[2].p=float4(0,1,0,1);e[0]=uint3(0,1,2);}";
                auto compiled = CompileHlslToSignedDxil(source, "Main", ShaderStage::Mesh, 6);
                if (!compiled.success) return false;
                mesh_shaders.push_back(std::move(compiled.bytecode));
            }
            if (!CreateMeshCacheFixtures(dev, rs, mesh_shaders)) return false;
        }
        const BOOL flushed = diag->FlushPipelineLibrary();
        xsx::d3d::XsxAsyncPsoTelemetry atel{};
        diag->GetAsyncPsoTelemetry(&atel);
        for (void* p : psos) if (p) Vtbl<RelFn>(p, 0x10)(p);
        Vtbl<RelFn>(cl, 0x10)(cl);
        Vtbl<RelFn>(alloc, 0x10)(alloc);
        Vtbl<RelFn>(q, 0x10)(q);
        rb->Release();
        uav->Release();
        rs->Release();
        diag->Release();
        Vtbl<RelFn>(dev, 0x10)(dev);

        if (create_errs.load() != 0 || !flushed || atel.async_completed < static_cast<std::uint64_t>(kNumPsos) ||
            atel.plib_stores < static_cast<std::uint64_t>(kNumPsos) ||
            out[0] != 1015u || out[3] != 1018u) {
            std::fprintf(stderr, "[FAIL] PKT-22 Run A async PSO build/store failed: errs=%d flushed=%d async=%llu stores=%llu out=[%u..%u]\n",
                         create_errs.load(), flushed,
                         static_cast<unsigned long long>(atel.async_completed),
                         static_cast<unsigned long long>(atel.plib_stores),
                         out[0], out[3]);
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
    }

    // --- Durchlauf B: Neustart-Reload aus persistierter .plib -> alle 16 PSOs treffen LoadComputePipeline! ---
    std::vector<std::filesystem::path> segments;
    for (const auto& ent : std::filesystem::directory_iterator(cache_dir, ec)) {
        if (ent.path().extension() == L".plib") segments.push_back(ent.path());
    }
    if (segments.size() < 2) {
        std::fprintf(stderr, "[FAIL] Independent native pipeline checkpoints missing\n");
        SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
        return false;
    }
    const auto plib_file = segments.back();

    // Convert one test checkpoint to the previous on-disk format. Reload
    // must find all sixteen descriptors across both storage formats.
    const auto segment = segments.front();
    const auto stem = segment.stem().wstring();
    const auto split = stem.find(L".segment-");
    if (split == stem.npos) return false;
    const auto legacy = segment.parent_path() / (stem.substr(0, split) + L".plib");
    {
        std::ifstream src(segment, std::ios::binary);
        std::vector<char> blob{std::istreambuf_iterator<char>(src), {}};
        if (blob.size() < 48) return false;
        UINT64 n = 0, digest = 14695981039346656037ull;
        std::memcpy(&n, blob.data() + 32, sizeof(n));
        if (n == 0 || n > blob.size() - 48) return false;
        blob.resize(48 + static_cast<size_t>(n));
        for (size_t i = 48; i < blob.size(); ++i) {
            digest ^= static_cast<unsigned char>(blob[i]);
            digest *= 1099511628211ull;
        }
        const UINT version = 1, index_bytes = 0;
        std::memcpy(blob.data() + 8, &version, sizeof(version));
        std::memcpy(blob.data() + 20, &index_bytes, sizeof(index_bytes));
        std::memcpy(blob.data() + 40, &digest, sizeof(digest));
        std::ofstream out(legacy, std::ios::binary);
        if (!out.write(blob.data(), static_cast<std::streamsize>(blob.size()))) return false;
    }
    if (!std::filesystem::remove(segment, ec)) return false;
    const auto legacy_time = std::filesystem::last_write_time(legacy);

    // Model a compatible predecessor in this private cache. The real pipeline
    // descriptor and bytecode must still pass the driver's LoadComputePipeline.
    const auto current_fp = GetEffectiveCompilerFingerprint64();
    const auto previous_fp = current_fp ^ 0x16AC72u;
    const auto original_fp = current_fp ^ 0x231876u;
    char map_name[64]{};
    std::snprintf(map_name, sizeof(map_name), "native_stage_names_%016llx.tsv",
                  static_cast<unsigned long long>(current_fp));
    {
        std::fstream file(plib_file, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(24);
        file.write(reinterpret_cast<const char*>(&original_fp), sizeof(original_fp));
        char predecessor[20]{};
        std::snprintf(predecessor, sizeof(predecessor), "%016llx", static_cast<unsigned long long>(previous_fp));
        std::ofstream names(cache_dir / map_name);
        names << predecessor << '\n';
        char older_map[64]{}, older_header[20]{};
        std::snprintf(older_map, sizeof(older_map), "native_stage_names_%016llx.tsv", static_cast<unsigned long long>(previous_fp));
        std::snprintf(older_header, sizeof(older_header), "%016llx", static_cast<unsigned long long>(original_fp));
        std::ofstream(cache_dir / older_map) << older_header << '\n';
        for (const auto& entry : std::filesystem::directory_iterator(cache_dir)) {
            if (entry.path().extension() != ".dxilc") continue;
            const auto key = entry.path().stem().string();
            names << key << '\t' << key << '\n';
        }
        if (!file || !names) return false;
    }

    {
        xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.version = 0x20004u;
        void* dev2 = nullptr;
        if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev2)) || !dev2) {
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
        xsx::d3d::IXsxD3D12Diagnostics* diag2 = nullptr;
        Vtbl<QiFn>(dev2, 0x00)(dev2, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag2));
        ID3D12Device* nat_dev2 = diag2->GetNativeDevice();

        D3D12_ROOT_PARAMETER rp{};
        rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp.Descriptor = {0, 0};
        D3D12_ROOT_SIGNATURE_DESC rs_d{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        HMODULE h_d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto p_ser = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**)>(
            GetProcAddress(h_d3d12, "D3D12SerializeRootSignature"));
        ID3DBlob* rs_blob = nullptr;
        p_ser(&rs_d, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr);
        ID3D12RootSignature* rs2 = nullptr;
        nat_dev2->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs2));
        rs_blob->Release();

        std::vector<void*> psos2(kNumPsos, nullptr);
        bool replaced_while_mapped = false;
        for (int i = 0; i < kNumPsos; ++i) {
            if (i == kNumPsos / 2) replaced_while_mapped = diag2->FlushPipelineLibrary() != FALSE;
            D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
            cd.pRootSignature = rs2;
            cd.CS = {cs_blobs[i].data(), cs_blobs[i].size() * sizeof(std::uint32_t)};
            Vtbl<CreateComputePsoFn>(dev2, 0x58)(dev2, &cd, xsx::d3d::kIidID3D12PipelineState, &psos2[i]);
        }

        if (!CreateMeshCacheFixtures(dev2, rs2, mesh_shaders)) return false;
        xsx::d3d::XsxAsyncPsoTelemetry atel2{};
        diag2->GetAsyncPsoTelemetry(&atel2);
        for (void* p : psos2) if (p) Vtbl<RelFn>(p, 0x10)(p);
        rs2->Release();
        diag2->Release();
        Vtbl<RelFn>(dev2, 0x10)(dev2);

        if (!replaced_while_mapped || std::filesystem::last_write_time(legacy) != legacy_time ||
            atel2.plib_hits != kNumPsos + mesh_shaders.size()) {
            std::fprintf(stderr, "[FAIL] PKT-22 Run B .plib reload expected %zu hits, got %llu\n",
                         kNumPsos + mesh_shaders.size(), static_cast<unsigned long long>(atel2.plib_hits));
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
    }

    // --- Durchlauf C: Korrupte .plib-Datei wird selbstheilend verworfen ---
    {
        std::uint8_t bad_plib[128]{};
        std::memcpy(bad_plib, "XSXPLIB1", 8u);
        for (std::size_t k = 8u; k < sizeof(bad_plib); ++k) bad_plib[k] = static_cast<std::uint8_t>(0xA5u ^ k);
        HANDLE hc = CreateFileW(plib_file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hc == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "[FAIL] PKT-22 Run C could not open '%ls' for corruption write (err=%lu)\n",
                         plib_file.c_str(), GetLastError());
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
        DWORD wr = 0u;
        (void)WriteFile(hc, bad_plib, static_cast<DWORD>(sizeof(bad_plib)), &wr, nullptr);
        CloseHandle(hc);
        xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
        params.version = 0x20004u;
        void* dev3 = nullptr;
        if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev3)) || !dev3) {
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
        xsx::d3d::IXsxD3D12Diagnostics* diag3 = nullptr;
        Vtbl<QiFn>(dev3, 0x00)(dev3, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag3));
        xsx::d3d::XsxAsyncPsoTelemetry atel3{};
        diag3->GetAsyncPsoTelemetry(&atel3);
        diag3->Release();
        Vtbl<RelFn>(dev3, 0x10)(dev3);

        if (atel3.plib_corrupt_resets != 1ULL) {
            std::fprintf(stderr, "[FAIL] PKT-22 Run C corrupt .plib recovery counter mismatch: %llu\n",
                         static_cast<unsigned long long>(atel3.plib_corrupt_resets));
            SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
            return false;
        }
    }

    SetEnvironmentVariableW(L"XSX_SHADER_CACHE_DIR", nullptr);
    std::filesystem::remove_all(cache_dir, ec);
    std::printf("[PASS] PKT-22 pipeline library reloaded %d compute and %zu mesh pipelines, corrupt recovery verified\n",
                kNumPsos, mesh_shaders.size());
    return true;
}

bool LoadCorpusFile(const std::filesystem::path& p, std::vector<std::uint8_t>& out) {
    std::FILE* f = nullptr;
    if (fopen_s(&f, p.string().c_str(), "rb") != 0 || !f) return false;
    std::fseek(f, 0, SEEK_END);
    const long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz <= 0) { std::fclose(f); return false; }
    out.resize(static_cast<std::size_t>(sz));
    const std::size_t rd = std::fread(out.data(), 1u, out.size(), f);
    std::fclose(f);
    return rd == out.size();
}

bool TestCorpusBreakableGlassAndLargeMsPsPsos(const std::filesystem::path& bin_dir) {
    std::filesystem::path corpus_dir = bin_dir.parent_path().parent_path() / L"sandbox" / L"shader_corpus";
    std::error_code ec;
    if (!std::filesystem::exists(corpus_dir, ec)) {
        corpus_dir = L"sandbox/shader_corpus";
    }
    if (!std::filesystem::exists(corpus_dir, ec)) {
        corpus_dir = L"I:/1-gta6xbox/emulator/sandbox/shader_corpus";
    }
    if (!std::filesystem::exists(corpus_dir / L"a359808ba1508e436fa97abcd302068a88b3c3da0ace1e0e26d9a9f1538e035c_ms.dxbc", ec)) {
        std::printf("[SKIP] PKT-25 Corpus MS+PS PSO test skipped (sandbox/shader_corpus absent)\n");
        return true;
    }

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        return false;
    }

    using RelFn = ULONG(WINAPI*)(void*);
    using CreateRsFn = HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
    using CreateStreamFn = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);

    HMODULE h_d3d12_xs = GetModuleHandleW(L"d3d12_xs.dll");
    auto p_ser_v = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**)>(
        h_d3d12_xs ? GetProcAddress(h_d3d12_xs, "D3D12SerializeVersionedRootSignature") : nullptr);
    if (!p_ser_v) return false;

    const D3D12_DESCRIPTOR_RANGE_FLAGS vol_flags =
        D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE;
    const D3D12_DESCRIPTOR_RANGE1 r0_sp3[3] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 64u, 0u, 0u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 512u, 0u, 0u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16u, 0u, 0u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
    };
    const D3D12_DESCRIPTOR_RANGE1 r0_split[4] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 64u, 0u, 0u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7u, 0u, 0u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 504u, 8u, 0u, vol_flags, 8u},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 16u, 0u, 0u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
    };
    const D3D12_DESCRIPTOR_RANGE1 r1[2] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 64u, 0u, 1u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 300u, 0u, 1u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
    };
    const D3D12_DESCRIPTOR_RANGE1 r2[1] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_CBV, 16u, 0u, 2u, vol_flags, D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND},
    };

    const UINT kSamplerRegs[13] = {0u, 3u, 6u, 9u, 12u, 15u, 20u, 25u, 28u, 29u, 30u, 31u, 32u};
    D3D12_STATIC_SAMPLER_DESC ss[13]{};
    for (int i = 0; i < 13; ++i) {
        ss[i].Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss[i].AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        ss[i].AddressV = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        ss[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        ss[i].ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        ss[i].MaxLOD = D3D12_FLOAT32_MAX;
        ss[i].ShaderRegister = kSamplerRegs[i];
        ss[i].RegisterSpace = 1u;
        ss[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }

    auto make_guest_rs = [&](UINT p3_reg, UINT p3_space, ID3D12RootSignature** out_rs) -> bool {
        D3D12_ROOT_PARAMETER1 rps[5]{};
        rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rps[0].DescriptorTable = (p3_space == 0u && p3_reg == 7u)
                                     ? D3D12_ROOT_DESCRIPTOR_TABLE1{4u, r0_split}
                                     : D3D12_ROOT_DESCRIPTOR_TABLE1{3u, r0_sp3};
        rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rps[1].DescriptorTable = {2u, r1};
        rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rps[2].DescriptorTable = {1u, r2};
        rps[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        rps[3].Descriptor = {p3_reg, p3_space, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
        rps[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rps[4].Constants = {500u, 0u, 2u};

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
        vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        vrs.Desc_1_1.NumParameters = 5u;
        vrs.Desc_1_1.pParameters = rps;
        vrs.Desc_1_1.NumStaticSamplers = 13u;
        vrs.Desc_1_1.pStaticSamplers = ss;
        vrs.Desc_1_1.Flags = D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
                             D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
        ID3DBlob* blob = nullptr;
        ID3DBlob* err = nullptr;
        if (FAILED(p_ser_v(&vrs, &blob, &err)) || !blob) {
            if (err) {
                std::fprintf(stderr, "[FAIL] PKT-25 SerializeRS err: %.*s\n",
                             static_cast<int>(err->GetBufferSize()), static_cast<const char*>(err->GetBufferPointer()));
                err->Release();
            }
            return false;
        }
        const HRESULT hr = Vtbl<CreateRsFn>(dev, 0x80)(
            dev, 0u, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(out_rs));
        blob->Release();
        return SUCCEEDED(hr) && *out_rs != nullptr;
    };

    ID3D12RootSignature* rs_glass = nullptr;
    ID3D12RootSignature* rs_big = nullptr;
    if (!make_guest_rs(4u, 3u, &rs_glass) || !make_guest_rs(7u, 0u, &rs_big)) {
        Vtbl<RelFn>(dev, 0x10)(dev);
        return false;
    }

    struct CaseSpec {
        const char* label;
        const wchar_t* ms_file;
        const wchar_t* ps_file;
        ID3D12RootSignature* rs;
        UINT num_rtv;
        DXGI_FORMAT dsv_fmt;
    };
    const CaseSpec cases[3] = {
        {
            "BreakableGlassLow",
            L"a359808ba1508e436fa97abcd302068a88b3c3da0ace1e0e26d9a9f1538e035c_ms.dxbc",
            L"f9548fc35e2ce9469dafc392ef884471c182040ba04df003be9dc2b2e7b8e2a2_ps.dxbc",
            rs_glass,
            1u,
            DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        },
        {
            "BreakableGlassLow_AlphaPrepass",
            L"0da195286c4bb73205041f455f33e3d69f9cc8050568863489e7db93980881aa_ms.dxbc",
            L"9e0e21cb53ef6563543b65374e529e6e514d62dea179505ee85c4a03d3487236_ps.dxbc",
            rs_glass,
            3u,
            DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        },
        {
            "VehicleLivery_45KiB_MS_PS",
            L"01645cb5e9f55252e67187e5e75df04b9ed1b507f6a897204fcc9d9868c26ad6_ms.dxbc",
            L"090e015eb2ce2e355f1b317197e4ca0f9d88fa1e2b78dcf4c16306dc716058c6_ps.dxbc",
            rs_big,
            6u,
            DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
        },
    };

    bool all_ok = true;
    for (const auto& c : cases) {
        std::vector<std::uint8_t> ms_bytes, ps_bytes;
        if (!LoadCorpusFile(corpus_dir / c.ms_file, ms_bytes) || !LoadCorpusFile(corpus_dir / c.ps_file, ps_bytes)) {
            std::fprintf(stderr, "[FAIL] PKT-25 Corpus MS+PS missing for %s\n", c.label);
            all_ok = false;
            break;
        }
        struct alignas(void*) CorpusMsPsStream {
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE root_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
            ID3D12RootSignature* root;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE ms_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS;
            D3D12_SHADER_BYTECODE ms;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE ps_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
            D3D12_SHADER_BYTECODE ps;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE rtv_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
            D3D12_RT_FORMAT_ARRAY rtvs;
            D3D12_PIPELINE_STATE_SUBOBJECT_TYPE dsv_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT;
            DXGI_FORMAT dsv;
        } stream{};
        stream.root = c.rs;
        stream.ms = {ms_bytes.data(), ms_bytes.size()};
        stream.ps = {ps_bytes.data(), ps_bytes.size()};
        stream.rtvs.NumRenderTargets = c.num_rtv;
        for (UINT r = 0u; r < c.num_rtv; ++r) stream.rtvs.RTFormats[r] = DXGI_FORMAT_R16G16B16A16_FLOAT;
        stream.dsv = c.dsv_fmt;

        D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
        void* pso = nullptr;
        const HRESULT hr = Vtbl<CreateStreamFn>(dev, 0x2B0)(dev, &desc, xsx::d3d::kIidID3D12PipelineState, &pso);
        if (FAILED(hr) || !pso) {
            std::fprintf(stderr, "[FAIL] PKT-25 Native MS+PS PSO failed for %s (hr=0x%08lX)\n",
                         c.label, static_cast<unsigned long>(hr));
            all_ok = false;
            break;
        }
        Vtbl<RelFn>(pso, 0x10)(pso);
        std::printf("[PASS] PKT-25 Native RTX 4080 MS+PS PSO created for %s (rtvs=%u)\n", c.label, c.num_rtv);
    }

    rs_big->Release();
    rs_glass->Release();
    Vtbl<RelFn>(dev, 0x10)(dev);
    return all_ok;
}

} // namespace

bool TestPkt22AsyncPsoLibraryAndClzeroPatch(const std::filesystem::path& bin_dir) {
    const auto cache_dir = bin_dir / (L"test_pkt22_cache_" + std::to_wstring(GetCurrentProcessId()));
    if (!TestInRamClzeroAndZenPatch()) return false;
    if (!TestCompilerFingerprintAndSingleFlight(cache_dir)) return false;
    if (!TestAsyncPsoPoolAndPipelineLibrary(cache_dir)) return false;
    if (!TestCorpusBreakableGlassAndLargeMsPsPsos(bin_dir)) return false;
    return true;
}

} // namespace xsx::shader
