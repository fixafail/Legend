#include "d3d12_xs_pkt22_tests.h"
#include "test_title_buffer.h"
#include "test_root_signature.h"

#include "common/telemetry.h"
#include "shader/dxbc_container.h"
#include "shader/dxc_compiler.h"
#include "shader/shader_cache.h"
#include "shader/shader_recompiler.h"
#include "shims/d3d12_xs/d3d12_placed_heap_watch.h"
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
// Calls the patched zeroing function on a no-access page; true when the fault reached this handler (AUD-22, A22-04).
bool CallPatchedZeroExpectingFault(std::uint64_t (*fn)(std::uint8_t*, std::uint64_t), std::uint8_t* target) {
    __try {
        (void)fn(target, 2ULL);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return true;
    }
    return false;
}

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

    xsx::mem::ZenIsaPatchStats pst =
        xsx::mem::PatchZen2IsaSequenceInRamRegion(fn_bytes, sizeof(code_template), true);
    if (pst.clzero_sites != 2u || pst.monitorx_sites != 1u || pst.mwaitx_sites != 1u || !pst.trampoline_page) {
        std::fprintf(stderr, "[FAIL] PKT-22 ZenIsaPatcher unexpected match counts: clz=%u mon=%u mw=%u\n",
                     pst.clzero_sites, pst.monitorx_sites, pst.mwaitx_sites);
        xsx::mem::ReleaseZenTrampoline(pst);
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

    // AUD-22 (A22-04): a fault in a stub's stores (here a line in a no-access page) reaches the caller's handler: the
    // stubs' unwind data describe their two pushes. Without it the unwinder took the saved RDX as the return address.
    void* no_access = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
    const bool unwound = no_access && pst.function_table &&
                         CallPatchedZeroExpectingFault(fn, static_cast<std::uint8_t*>(no_access));
    if (no_access) VirtualFree(no_access, 0u, MEM_RELEASE);
    xsx::mem::ReleaseZenTrampoline(pst);
    VirtualFree(exec_mem, 0u, MEM_RELEASE);
    if (!unwound) {
        std::fprintf(stderr, "[FAIL] AUD-22 a fault in a CLZERO stub did not unwind to the caller's handler\n");
        return false;
    }

    // AUD-22 (A22-06): a prefix in front of a sequence makes it another instruction; such a site stays unpatched.
    {
        void* buf = VirtualAlloc(nullptr, 4096u, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!buf) return false;
        auto* b = static_cast<std::uint8_t*>(buf);
        static constexpr std::uint8_t kPrefixed[] = {0x90, 0x67, 0x0F, 0x01, 0xFC, 0x48, 0x83, 0xC0, 0x40, 0xC3};
        std::memcpy(b, kPrefixed, sizeof(kPrefixed));
        xsx::mem::ZenIsaPatchStats prefixed = xsx::mem::PatchZen2IsaSequenceInRamRegion(b, sizeof(kPrefixed), false);
        const bool untouched = prefixed.clzero_sites == 0u && prefixed.rejected_sites == 1u &&
                               std::memcmp(b, kPrefixed, sizeof(kPrefixed)) == 0 && !prefixed.trampoline_page;
        xsx::mem::ReleaseZenTrampoline(prefixed);
        VirtualFree(buf, 0u, MEM_RELEASE);
        if (!untouched) {
            std::fprintf(stderr, "[FAIL] AUD-22 a CLZERO behind an address-size prefix was patched\n");
            return false;
        }
    }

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
        auto p_ser = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**)>(
            reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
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
        // Bound through the title command list: a title buffer and its title address (PKT-27, RA P1-02).
        auto uav_title = xsx::test::CreateTitleBuffer(dev, diag, D3D12_HEAP_TYPE_DEFAULT, bdesc.Width, bdesc.Flags,
                                                      D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        uav = uav_title.native;
        nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rdesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb));

        // PKT-44 (DEC-225): a compute pipeline the title has not bound is translated in the background but built
        // natively only at its first bind. Every pipeline is bound once here (the last bind, #15, stays bound), so
        // all 16 are built and stored and run B can load them from the library.
        for (int i = 0; i < kNumPsos; ++i) Vtbl<SetPsoFn>(cl, 0xC8)(cl, psos[i]);
        Vtbl<SetCRsFn>(cl, 0x108)(cl, rs);
        Vtbl<SetCUavFn>(cl, 0x168)(cl, 0u, uav_title.va);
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
        xsx::test::ReleaseTitleBuffer(uav_title);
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
        auto p_ser = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**)>(
            reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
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

bool TestHeaplessVaDirSpillAndDispatchX() {
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) h_xmem = LoadLibraryW(L"xmem.dll");
    if (!h_xmem) return false;
    using XMemAllocPhysFn = BOOL(WINAPI*)(std::uint32_t, std::uintptr_t*, std::uintptr_t*);
    using XMemFreePhysFn = BOOL(WINAPI*)(std::uintptr_t, const std::uintptr_t*);
    using XMemVAllocFn = void*(WINAPI*)(void*, std::size_t, std::uint32_t, std::uint32_t, std::uint32_t);
    using XMemMapPhysFn = void*(WINAPI*)(void*, std::uintptr_t, const std::uintptr_t*);
    auto fn_alloc_phys = reinterpret_cast<XMemAllocPhysFn>(GetProcAddress(h_xmem, "XMemAllocatePhysicalPages"));
    auto fn_free_phys = reinterpret_cast<XMemFreePhysFn>(GetProcAddress(h_xmem, "XMemFreePhysicalPages"));
    auto fn_valloc = reinterpret_cast<XMemVAllocFn>(GetProcAddress(h_xmem, "XMemVirtualAlloc"));
    auto fn_map_phys = reinterpret_cast<XMemMapPhysFn>(GetProcAddress(h_xmem, "XMemMapPhysicalPages"));
    if (!fn_alloc_phys || !fn_free_phys || !fn_valloc || !fn_map_phys) return false;

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        return false;
    }

    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    using RelFn = ULONG(WINAPI*)(void*);
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**);
    using CreateFenceFn = HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    using CreateRsFn = HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
    using CreateCsPsoFn = HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
    using DeserPsoFn = HRESULT(WINAPI*)(void*, const void*, REFIID, void**);

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    if (FAILED(Vtbl<QiFn>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) || !diag) {
        Vtbl<RelFn>(dev, 0x10)(dev);
        return false;
    }
    diag->SetAllowGameRootSignatures(true);

    bool ok = true;

    // A. Compile all 52 real XboxBvhBuilder.dll DXBC compute PSOs when present on disk.
    const std::filesystem::path bvh_dll = L"I:\\1-gta6xbox\\GTA6\\XboxBvhBuilder.dll";
    std::error_code ec;
    if (std::filesystem::exists(bvh_dll, ec)) {
        std::vector<std::uint8_t> dll_bytes;
        if (!LoadCorpusFile(bvh_dll, dll_bytes)) {
            std::fprintf(stderr, "[FAIL] Failed to read XboxBvhBuilder.dll\n");
            diag->SetAllowGameRootSignatures(false);
            diag->Release();
            Vtbl<RelFn>(dev, 0x10)(dev);
            return false;
        }
        std::size_t pos = 0u;
        int bvh_psos = 0;
        while (pos + 32u <= dll_bytes.size()) {
            const auto* cur = dll_bytes.data() + pos;
            if (std::memcmp(cur, "DXBC", 4) == 0) {
                std::uint32_t total_sz = 0u, cc = 0u;
                std::memcpy(&total_sz, cur + 24u, 4u);
                std::memcpy(&cc, cur + 28u, 4u);
                if (total_sz >= 64u && total_sz <= 0x200000u && cc >= 1u && cc <= 32u && pos + total_sz <= dll_bytes.size()) {
                    const std::uint8_t* rts0_body = nullptr;
                    std::size_t rts0_sz = 0u;
                    for (std::uint32_t ci = 0u; ci < cc; ++ci) {
                        std::uint32_t coff = 0u;
                        std::memcpy(&coff, cur + 32u + ci * 4u, 4u);
                        if (coff + 8u <= total_sz && std::memcmp(cur + coff, "RTS0", 4) == 0) {
                            std::uint32_t csz = 0u;
                            std::memcpy(&csz, cur + coff + 4u, 4u);
                            if (coff + 8u + csz <= total_sz) {
                                rts0_body = cur + coff + 8u;
                                rts0_sz = csz;
                            }
                        }
                    }
                    ID3D12RootSignature* rs = nullptr;
                    if (!rts0_body || FAILED(Vtbl<CreateRsFn>(dev, 0x80)(
                                          dev, 0u, rts0_body, rts0_sz, __uuidof(ID3D12RootSignature),
                                          reinterpret_cast<void**>(&rs))) || !rs) {
                        std::fprintf(stderr, "[FAIL] XboxBvhBuilder RS #%d failed\n", bvh_psos);
                        ok = false;
                        break;
                    }
                    D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                    cd.pRootSignature = rs;
                    cd.CS = {cur, total_sz};
                    void* pso = nullptr;
                    const HRESULT phr = Vtbl<CreateCsPsoFn>(dev, 0x58)(
                        dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso);
                    rs->Release();
                    if (FAILED(phr) || !pso) {
                        std::fprintf(stderr, "[FAIL] XboxBvhBuilder PSO #%d failed hr=0x%08lX\n",
                                     bvh_psos, static_cast<unsigned long>(phr));
                        ok = false;
                        break;
                    }
                    Vtbl<RelFn>(pso, 0x10)(pso);
                    ++bvh_psos;
                    pos += total_sz;
                    continue;
                }
            }
            ++pos;
        }
        if (ok && bvh_psos != 52) {
            std::fprintf(stderr, "[FAIL] Expected 52 XboxBvhBuilder PSOs, built %d\n", bvh_psos);
            ok = false;
        } else if (ok) {
            std::printf("[PASS] Built all %d native RTX 4080 Compute PSOs directly from XboxBvhBuilder.dll\n", bvh_psos);
        }
    }

    // B. Heapless spilled-user-data CS execution using _xsx_user_spill (t997), _xsx_va_dir (t998),
    //    DispatchX (+0x280, flags=0x20), BarrierGroups (+0x490), Wait (+0x248), Write64 (+0x240), and >65,535 fold.
    if (ok) {
        std::uintptr_t pfn_cnt = 2u;
        std::uintptr_t pfns[2]{};
        if (!fn_alloc_phys(0u, &pfn_cnt, pfns) || pfn_cnt != 2u) {
            ok = false;
        } else {
            auto* src_ptr = static_cast<std::uint32_t*>(fn_valloc(nullptr, 65536u, 0x20402000u, 0x21u, 0x2004u));
            auto* dst_ptr = static_cast<std::uint32_t*>(fn_valloc(nullptr, 65536u, 0x20402000u, 0x21u, 0x2004u));
            if (!src_ptr || !dst_ptr ||
                fn_map_phys(src_ptr, 1u, &pfns[0]) != src_ptr ||
                fn_map_phys(dst_ptr, 1u, &pfns[1]) != dst_ptr) {
                ok = false;
            } else {
                for (std::uint32_t i = 0u; i < 64u; ++i) {
                    src_ptr[i] = 0x11223344u + i;
                    dst_ptr[i] = 0u;
                }

                HMODULE h_d3d12_xs = GetModuleHandleW(L"d3d12_xs.dll");
                auto p_ser_v = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**)>(
                    h_d3d12_xs ? GetProcAddress(h_d3d12_xs, "D3D12SerializeVersionedRootSignature") : nullptr);
                D3D12_ROOT_PARAMETER1 rp0{};
                rp0.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                rp0.Constants = {0u, 0u, 20u};
                D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
                vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
                vrs.Desc_1_1.NumParameters = 1u;
                vrs.Desc_1_1.pParameters = &rp0;
                ID3DBlob* rs_blob = nullptr;
                ID3D12RootSignature* rs = nullptr;
                if (!p_ser_v || FAILED(p_ser_v(&vrs, &rs_blob, nullptr)) || !rs_blob ||
                    FAILED(Vtbl<CreateRsFn>(dev, 0x80)(dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                                       __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&rs)))) {
                    ok = false;
                }
                if (rs_blob) rs_blob->Release();

                auto append_u32 = [](std::vector<std::uint8_t>& v, std::uint32_t x) {
                    const std::size_t o = v.size();
                    v.resize(o + 4u);
                    std::memcpy(v.data() + o, &x, 4u);
                };
                auto make_spilled_fspx_dxbc = [&](const std::vector<std::uint32_t>& isa,
                                                  std::uint16_t tx, std::uint16_t ty, std::uint16_t tz,
                                                  std::uint32_t const_dwords) -> std::vector<std::uint8_t> {
                    std::vector<std::uint8_t> pkt(28u, 0u);
                    std::memcpy(pkt.data() + 12u, &tx, 2u);
                    std::memcpy(pkt.data() + 14u, &ty, 2u);
                    std::memcpy(pkt.data() + 16u, &tz, 2u);
                    const std::uint32_t rsrc1 = 1u;
                    const std::uint32_t rsrc2 = (2u << 1) | (1u << 7); // user_sgprs=2, tgid_x=1
                    std::memcpy(pkt.data() + 20u, &rsrc1, 4u);
                    std::memcpy(pkt.data() + 24u, &rsrc2, 4u);

                    std::vector<std::uint8_t> kind7;
                    append_u32(kind7, 0x403u);
                    append_u32(kind7, 0x18u + 64u - 0x14u);
                    append_u32(kind7, static_cast<std::uint32_t>(isa.size()));
                    append_u32(kind7, 0u);
                    append_u32(kind7, 0u);
                    append_u32(kind7, 0x40u);
                    // 0x41 record: RootConstants b0 at sgpr=16, root_idx=0, desc_dwords=const_dwords
                    append_u32(kind7, 0x41u);
                    append_u32(kind7, 0x002u);
                    append_u32(kind7, 0u);
                    append_u32(kind7, 0u);
                    append_u32(kind7, 0u);
                    append_u32(kind7, (16u << 8) | const_dwords);
                    append_u32(kind7, 0u);
                    append_u32(kind7, 0u);
                    // 0x43 footer
                    append_u32(kind7, 0x43u);
                    for (int k = 0; k < 7; ++k) append_u32(kind7, 0u);

                    std::vector<std::uint8_t> code_bytes(isa.size() * 4u);
                    std::memcpy(code_bytes.data(), isa.data(), code_bytes.size());

                    std::vector<std::uint8_t> fspx;
                    fspx.insert(fspx.end(), {'F', 'S', 'P', 'X'});
                    append_u32(fspx, 1u);
                    append_u32(fspx, 3u);
                    append_u32(fspx, 0u);
                    const std::uint32_t off0 = 16u + 48u;
                    const std::uint32_t off1 = off0 + static_cast<std::uint32_t>(pkt.size());
                    const std::uint32_t off2 = off1 + static_cast<std::uint32_t>(code_bytes.size());
                    const std::uint32_t tbl[12] = {
                        0u, off0, static_cast<std::uint32_t>(pkt.size()), 0u,
                        6u, off1, static_cast<std::uint32_t>(code_bytes.size()), 0u,
                        7u, off2, static_cast<std::uint32_t>(kind7.size()), 0u,
                    };
                    for (std::uint32_t w : tbl) append_u32(fspx, w);
                    fspx.insert(fspx.end(), pkt.begin(), pkt.end());
                    fspx.insert(fspx.end(), code_bytes.begin(), code_bytes.end());
                    fspx.insert(fspx.end(), kind7.begin(), kind7.end());
                    const std::uint32_t flen = static_cast<std::uint32_t>(fspx.size());
                    std::memcpy(fspx.data() + 12u, &flen, 4u);

                    std::vector<std::uint8_t> psv0(60u, 0u);
                    const std::uint32_t isz = 52u;
                    std::memcpy(psv0.data(), &isz, 4u);
                    psv0[4u + 24u] = 5u;
                    const std::uint32_t tx32 = tx, ty32 = ty, tz32 = tz;
                    std::memcpy(psv0.data() + 4u + 0x24u, &tx32, 4u);
                    std::memcpy(psv0.data() + 4u + 0x28u, &ty32, 4u);
                    std::memcpy(psv0.data() + 4u + 0x2Cu, &tz32, 4u);

                    std::vector<std::uint8_t> dxbc;
                    const std::uint32_t c0 = 40u;
                    const std::uint32_t c1 = c0 + 8u + static_cast<std::uint32_t>(psv0.size());
                    const std::uint32_t tot = c1 + 8u + flen;
                    dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
                    for (int i = 0; i < 4; ++i) append_u32(dxbc, 0u);
                    append_u32(dxbc, 1u);
                    append_u32(dxbc, tot);
                    append_u32(dxbc, 2u);
                    append_u32(dxbc, c0);
                    append_u32(dxbc, c1);
                    dxbc.insert(dxbc.end(), {'P', 'S', 'V', '0'});
                    append_u32(dxbc, static_cast<std::uint32_t>(psv0.size()));
                    dxbc.insert(dxbc.end(), psv0.begin(), psv0.end());
                    dxbc.insert(dxbc.end(), {'A', 'C', 'C', 'C'});
                    append_u32(dxbc, flen);
                    dxbc.insert(dxbc.end(), fspx.begin(), fspx.end());
                    return dxbc;
                };

                // s_load_dwordx4 s[4:7], s[0:1], 0; v_lshlrev_b32 v3, 2, v0;
                // global_load_dword v4, v3, s[4:5]; v_add_nc_u32 v5, 1, v4;
                // global_store_dword v3, v5, s[6:7]; s_endpgm
                const std::vector<std::uint32_t> isa = {
                    (0x3Du << 26) | (2u << 18) | (4u << 6) | 0u, (0x7Du << 25),
                    EncVop2(26u, 3u, 0u, 130u),
                    (0x37u << 26) | (12u << 18) | (2u << 14), (4u << 24) | (4u << 16) | 3u,
                    EncVop2(37u, 5u, 4u, 129u),
                    (0x37u << 26) | (28u << 18) | (2u << 14), (6u << 16) | (5u << 8) | 3u,
                    EncSopp(1u, 0),
                };
                const auto dxbc = make_spilled_fspx_dxbc(isa, 64u, 1u, 1u, 20u);

                void* pso = nullptr;
                void* fold_pso = nullptr;
                void* q = nullptr;
                void* alloc = nullptr;
                void* cl = nullptr;
                ID3D12Fence* gate = nullptr;

                D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
                cd.pRootSignature = rs;
                cd.CS = {dxbc.data(), dxbc.size()};
                const auto fold_dxbc = make_spilled_fspx_dxbc({EncSopp(1u, 0)}, 64u, 1u, 1u, 20u);
                D3D12_COMPUTE_PIPELINE_STATE_DESC fold_cd{};
                fold_cd.pRootSignature = rs;
                fold_cd.CS = {fold_dxbc.data(), fold_dxbc.size()};
                D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};

                if (ok && rs &&
                    SUCCEEDED(Vtbl<CreateCsPsoFn>(dev, 0x58)(dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso)) && pso &&
                    SUCCEEDED(Vtbl<CreateCsPsoFn>(dev, 0x58)(dev, &fold_cd, xsx::d3d::kIidID3D12PipelineState, &fold_pso)) && fold_pso &&
                    SUCCEEDED(Vtbl<CreateQFn>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &q)) && q &&
                    SUCCEEDED(Vtbl<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc)) && alloc &&
                    SUCCEEDED(Vtbl<CreateClFn>(dev, 0x60)(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                          xsx::d3d::kIidID3D12GraphicsCommandList, &cl)) && cl &&
                    SUCCEEDED(Vtbl<CreateFenceFn>(dev, 0x120)(dev, 0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) && gate) {
                    const std::uint64_t src_addr = reinterpret_cast<std::uint64_t>(src_ptr);
                    const std::uint64_t dst_addr = reinterpret_cast<std::uint64_t>(dst_ptr);
                    std::uint32_t rc[20]{};
                    rc[0] = static_cast<std::uint32_t>(src_addr & 0xFFFFFFFFULL);
                    rc[1] = static_cast<std::uint32_t>(src_addr >> 32);
                    rc[2] = static_cast<std::uint32_t>(dst_addr & 0xFFFFFFFFULL);
                    rc[3] = static_cast<std::uint32_t>(dst_addr >> 32);
                    volatile std::uint64_t bop64 = 0ULL;

                    Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, rs);
                    Vtbl<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso);
                    Vtbl<void(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(cl, 0x138)(cl, 0u, 20u, rc, 0u);
                    // Heapless DispatchX (+0x280) with flags=0x20 (64 threads -> 1 group)
                    Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT, UINT)>(cl, 0x280)(cl, 64u, 1u, 1u, 0x20u);
                    // Barrier (+0x490) + SyncBottomOfPipeX (+0x420) + Write64BitValueBottomOfPipeX (+0x240)
                    Vtbl<void(WINAPI*)(void*, UINT, const void*)>(cl, 0x490)(cl, 0u, nullptr);
                    Vtbl<void(WINAPI*)(void*, UINT, UINT, std::uint64_t, SIZE_T)>(cl, 0x420)(cl, 0u, 0u, 0ULL, 0u);
                    Vtbl<void(WINAPI*)(void*, std::uint64_t, UINT64, UINT, UINT)>(cl, 0x240)(
                        cl, reinterpret_cast<std::uint64_t>(&bop64), 0x0123456789ABCDEFULL, 0u, 0u);
                    // Direct >65,535 Dispatch fold validation
                    Vtbl<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, fold_pso);
                    Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(cl, 0x70)(cl, 70000u, 1u, 1u);
                    Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);

                    void* lists[1] = {cl};
                    Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, lists);
                    Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(q, 0x80)(q, gate, 1ULL);
                    gate->SetEventOnCompletion(1ULL, nullptr);

                    if (dst_ptr[0] != 0x11223345u || dst_ptr[63] != 0x11223344u + 64u ||
                        bop64 != 0x0123456789ABCDEFULL ||
                        diag->GetNativeDevice()->GetDeviceRemovedReason() != S_OK) {
                        std::fprintf(stderr, "[FAIL] Spilled heapless DispatchX/VA-dir check: dst0=0x%08X dst63=0x%08X bop64=0x%llX src=%p dst=%p\n",
                                     dst_ptr[0], dst_ptr[63], static_cast<unsigned long long>(bop64),
                                     static_cast<void*>(src_ptr), static_cast<void*>(dst_ptr));
                        ok = false;
                    } else {
                        std::printf("[PASS] Heapless spilled CS (_xsx_user_spill + _xsx_va_dir + DispatchX + Write64 + >65535 fold) verified\n");
                    }
                    // PKT-33 (RA N-01): a loop without exit (s_branch to itself) stops at the cap in every lane and
                    // leaves a record each; the device stays intact. Negative control: the program above left none.
                    const UINT records_before = diag->DrainShaderNetReports();
                    const auto loop_dxbc = make_spilled_fspx_dxbc({EncSopp(0u, 0), EncSopp(2u, -1), EncSopp(1u, 0)}, 64u, 1u, 1u, 20u);
                    D3D12_COMPUTE_PIPELINE_STATE_DESC loop_cd{};
                    loop_cd.pRootSignature = rs;
                    loop_cd.CS = {loop_dxbc.data(), loop_dxbc.size()};
                    void* loop_pso = nullptr;
                    void* loop_alloc = nullptr;
                    void* loop_cl = nullptr;
                    if (ok && SUCCEEDED(Vtbl<CreateCsPsoFn>(dev, 0x58)(dev, &loop_cd, xsx::d3d::kIidID3D12PipelineState, &loop_pso)) &&
                        loop_pso &&
                        SUCCEEDED(Vtbl<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                                                 &loop_alloc)) && loop_alloc &&
                        SUCCEEDED(Vtbl<CreateClFn>(dev, 0x60)(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, loop_alloc, nullptr,
                                                              xsx::d3d::kIidID3D12GraphicsCommandList, &loop_cl)) && loop_cl) {
                        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(loop_cl, 0x108)(loop_cl, rs);
                        Vtbl<void(WINAPI*)(void*, void*)>(loop_cl, 0xC8)(loop_cl, loop_pso);
                        Vtbl<void(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(loop_cl, 0x138)(loop_cl, 0u, 20u, rc, 0u);
                        Vtbl<void(WINAPI*)(void*, UINT, UINT, UINT)>(loop_cl, 0x70)(loop_cl, 1u, 1u, 1u);
                        Vtbl<HRESULT(WINAPI*)(void*)>(loop_cl, 0x48)(loop_cl);
                        void* loop_lists[1] = {loop_cl};
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, loop_lists);
                        Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(q, 0x80)(q, gate, 2ULL);
                        gate->SetEventOnCompletion(2ULL, nullptr);
                        const UINT records_after = diag->DrainShaderNetReports();
                        const HRESULT removed = diag->GetNativeDevice()->GetDeviceRemovedReason();
                        if (records_before != 0u || records_after < records_before + 64u || removed != S_OK) {
                            std::fprintf(stderr, "[FAIL] PKT-33 loop net: records before=%u after=%u removed=0x%08lX\n", records_before,
                                         records_after, static_cast<unsigned long>(removed));
                            ok = false;
                        } else {
                            std::printf("[PASS] PKT-33 a loop without exit stops at the cap and reports each lane (%u records)\n",
                                        records_after - records_before);
                        }
                    } else {
                        std::fprintf(stderr, "[FAIL] PKT-33 loop net setup failed\n");
                        ok = false;
                    }
                    if (loop_cl) Vtbl<RelFn>(loop_cl, 0x10)(loop_cl);
                    if (loop_alloc) Vtbl<RelFn>(loop_alloc, 0x10)(loop_alloc);
                    if (loop_pso) Vtbl<RelFn>(loop_pso, 0x10)(loop_pso);
                } else {
                    std::fprintf(stderr, "[FAIL] Setup for HeaplessVaDirSpillAndDispatchX failed\n");
                    ok = false;
                }

                // C. Loose FSPX Compute PSO at Device +0x218 (plus dummy 0x887E0002 negative probe)
                if (ok && rs) {
                    std::uint8_t loose_pkt[28]{};
                    const std::uint16_t t16 = 64u, one16 = 1u;
                    std::memcpy(loose_pkt + 12u, &t16, 2u);
                    std::memcpy(loose_pkt + 14u, &one16, 2u);
                    std::memcpy(loose_pkt + 16u, &one16, 2u);
                    const std::uint32_t rsrc2 = (1u << 7);
                    std::memcpy(loose_pkt + 24u, &rsrc2, 4u);
                    const std::uint32_t loose_code[1] = {EncSopp(1u, 0)};
                    std::vector<std::uint8_t> loose_meta;
                    append_u32(loose_meta, 2u);
                    append_u32(loose_meta, 4u + 32u); // head=0x0c -> body_sz + 0x0c == 48 (16 header + 32 footer)
                    append_u32(loose_meta, 1u);
                    append_u32(loose_meta, 0u);
                    append_u32(loose_meta, 0x43u);
                    for (int k = 0; k < 7; ++k) append_u32(loose_meta, 0u);

                    const std::uint64_t ldesc[9] = {
                        reinterpret_cast<std::uint64_t>(rs),
                        reinterpret_cast<std::uint64_t>(loose_pkt), sizeof(loose_pkt),
                        0ULL, 0ULL,
                        reinterpret_cast<std::uint64_t>(loose_code), sizeof(loose_code),
                        reinterpret_cast<std::uint64_t>(loose_meta.data()), loose_meta.size(),
                    };
                    void* lpso = nullptr;
                    const HRESULT lhr = Vtbl<DeserPsoFn>(dev, 0x218)(dev, ldesc, xsx::d3d::kIidID3D12PipelineState, &lpso);
                    const std::uint64_t bad_desc[4]{1, 2, 3, 4};
                    void* bad_pso = reinterpret_cast<void*>(1);
                    const HRESULT bhr = Vtbl<DeserPsoFn>(dev, 0x218)(dev, bad_desc, xsx::d3d::kIidID3D12PipelineState, &bad_pso);
                    if (FAILED(lhr) || !lpso || bhr != static_cast<HRESULT>(0x887E0002L) || bad_pso != nullptr) {
                        std::fprintf(stderr, "[FAIL] Loose FSPX +0x218 failed: lhr=0x%08lX lpso=%p bhr=0x%08lX\n",
                                     static_cast<unsigned long>(lhr), lpso, static_cast<unsigned long>(bhr));
                        ok = false;
                    } else {
                        std::printf("[PASS] Loose FSPX Compute PSO (+0x218) built and dummy probe preserved 0x887E0002\n");
                    }
                    if (lpso) Vtbl<RelFn>(lpso, 0x10)(lpso);
                }

                if (gate) gate->Release();
                if (cl) Vtbl<RelFn>(cl, 0x10)(cl);
                if (alloc) Vtbl<RelFn>(alloc, 0x10)(alloc);
                if (q) Vtbl<RelFn>(q, 0x10)(q);
                if (fold_pso) Vtbl<RelFn>(fold_pso, 0x10)(fold_pso);
                if (pso) Vtbl<RelFn>(pso, 0x10)(pso);
                if (rs) rs->Release();
                if (src_ptr) fn_map_phys(src_ptr, 1u, nullptr);
                if (dst_ptr) fn_map_phys(dst_ptr, 1u, nullptr);
            }
            (void)fn_free_phys(2u, pfns);
        }
    }

    diag->SetAllowGameRootSignatures(false);
    diag->Release();
    Vtbl<RelFn>(dev, 0x10)(dev);
    return ok;
}

bool TestMilestone4HeapFormatsIndirectAndAliases() {
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) h_xmem = LoadLibraryW(L"xmem.dll");
    if (!h_xmem) return false;
    using XMemAllocPhysFn = BOOL(WINAPI*)(std::uint32_t, std::uintptr_t*, std::uintptr_t*);
    using XMemFreePhysFn = BOOL(WINAPI*)(std::uintptr_t, const std::uintptr_t*);
    using XMemVAllocFn = void*(WINAPI*)(void*, std::size_t, std::uint32_t, std::uint32_t, std::uint32_t);
    using XMemMapPhysFn = void*(WINAPI*)(void*, std::uintptr_t, const std::uintptr_t*);
    auto fn_alloc_phys = reinterpret_cast<XMemAllocPhysFn>(GetProcAddress(h_xmem, "XMemAllocatePhysicalPages"));
    auto fn_free_phys = reinterpret_cast<XMemFreePhysFn>(GetProcAddress(h_xmem, "XMemFreePhysicalPages"));
    auto fn_valloc = reinterpret_cast<XMemVAllocFn>(GetProcAddress(h_xmem, "XMemVirtualAlloc"));
    auto fn_map_phys = reinterpret_cast<XMemMapPhysFn>(GetProcAddress(h_xmem, "XMemMapPhysicalPages"));
    if (!fn_alloc_phys || !fn_free_phys || !fn_valloc || !fn_map_phys) return false;

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        return false;
    }

    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    using RelFn = ULONG(WINAPI*)(void*);
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**);
    using CreateFenceFn = HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    using CreateRsFn = HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
    using CreateCsPsoFn = HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
    using CreateHeapFn = HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using GetIncrFn = UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
    using CreateRtvFn = void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t);
    using CreateSrvFn = void(WINAPI*)(void*, void*, const D3D12_SHADER_RESOURCE_VIEW_DESC*, std::uint64_t);
    using CreateUavFn = void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, std::uint64_t);
    using HeapGetDescFn = D3D12_DESCRIPTOR_HEAP_DESC*(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_DESC*);
    using HeapGetStartFn = std::uint64_t(WINAPI*)(void*);
    using CreateCmdSigFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
    using CreateCommFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreatePlacedXFn = HRESULT(WINAPI*)(void*, std::uint64_t, const D3D12_RESOURCE_DESC1*, std::uint32_t, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using GetAllocInfoFn = D3D12_RESOURCE_ALLOCATION_INFO*(WINAPI*)(void*, D3D12_RESOURCE_ALLOCATION_INFO*, UINT, UINT, const D3D12_RESOURCE_DESC*);

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    if (FAILED(Vtbl<QiFn>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) || !diag) {
        Vtbl<RelFn>(dev, 0x10)(dev);
        return false;
    }
    diag->SetAllowGameRootSignatures(true);
    bool ok = true;

    // A. 1M Descriptor Heap Partition: [0..393216) persistent, [393216..960000) ring, [960000..999998) _xsx_va_dir
    void* cbv_heap_1m = nullptr;
    void* placed_1m_mem = nullptr;
    {
        if (xsx::d3d::FoldPlacedDescriptorSlot(393215ULL, 1000000ULL) != 393215u ||
            xsx::d3d::FoldPlacedDescriptorSlot(960000ULL, 1000000ULL) != 393216u ||
            xsx::d3d::FoldPlacedDescriptorSlot(1245183ULL, 1000000ULL) >= 960000u) {
            std::fprintf(stderr, "[FAIL] M4.A FoldPlacedDescriptorSlot boundary check failed\n");
            ok = false;
        }
        constexpr UINT kPlacedSlots1M = 1000000u;
        constexpr SIZE_T kPlacedBytes1M = static_cast<SIZE_T>(kPlacedSlots1M) * 32ULL;
        placed_1m_mem = VirtualAlloc(nullptr, kPlacedBytes1M, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        struct PlacedHeapDescExt {
            D3D12_DESCRIPTOR_HEAP_DESC base;
            std::uint64_t placed_ptr;
            std::uint64_t placed_size;
        } ext_hd{};
        ext_hd.base = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kPlacedSlots1M, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        ext_hd.placed_ptr = reinterpret_cast<std::uint64_t>(placed_1m_mem);
        ext_hd.placed_size = kPlacedBytes1M;
        const HRESULT hhr = placed_1m_mem
                                ? Vtbl<CreateHeapFn>(dev, 0x70)(dev, &ext_hd.base, xsx::d3d::kIidID3D12DescriptorHeap,
                                                                &cbv_heap_1m)
                                : E_OUTOFMEMORY;
        if (FAILED(hhr) || !cbv_heap_1m) {
            std::fprintf(stderr, "[FAIL] M4.A Create 1M placed shader-visible heap failed hr=0x%08lX\n",
                         static_cast<unsigned long>(hhr));
            ok = false;
        } else {
            // Write a placed word at logical slot 970000; heap sync folds it to 403216, never touching [960000..999998).
            auto* slot970k = static_cast<std::uint8_t*>(placed_1m_mem) + static_cast<SIZE_T>(970000u) * 32ULL;
            std::uint32_t dummy_tsharp[8]{};
            dummy_tsharp[0] = 1u;
            std::memcpy(slot970k, dummy_tsharp, sizeof(dummy_tsharp));
            D3D12_DESCRIPTOR_HEAP_DESC got_hd{};
            (void)Vtbl<HeapGetDescFn>(cbv_heap_1m, 0x40)(cbv_heap_1m, &got_hd);
            const std::uint64_t gpu0 = Vtbl<HeapGetStartFn>(cbv_heap_1m, 0x50)(cbv_heap_1m);
            std::printf("[PASS] M4.A 1M placed CBV_SRV_UAV heap created & partitioned (num=%u, gpu0=0x%llX)\n",
                        got_hd.NumDescriptors, static_cast<unsigned long long>(gpu0));
        }
    }

    // B. 16-bit & R9G9B9E5 RTV+UAV Promotion (67 -> 10, 86/115 -> 28) while keeping guest allocation footprint
    if (ok) {
        D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        D3D12_DESCRIPTOR_HEAP_DESC cbv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        void* rtv_heap = nullptr;
        void* cpu_uav_heap = nullptr;
        if (FAILED(Vtbl<CreateHeapFn>(dev, 0x70)(dev, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap)) || !rtv_heap ||
            FAILED(Vtbl<CreateHeapFn>(dev, 0x70)(dev, &cbv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &cpu_uav_heap)) || !cpu_uav_heap) {
            if (rtv_heap) Vtbl<RelFn>(rtv_heap, 0x10)(rtv_heap);
            if (cpu_uav_heap) Vtbl<RelFn>(cpu_uav_heap, 0x10)(cpu_uav_heap);
            ok = false;
        } else {
            const UINT rtv_incr = Vtbl<GetIncrFn>(dev, 0x78)(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            const UINT cbv_incr = Vtbl<GetIncrFn>(dev, 0x78)(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const std::uint64_t rtv0 = Vtbl<HeapGetStartFn>(rtv_heap, 0x48)(rtv_heap);
            const std::uint64_t cbv0 = Vtbl<HeapGetStartFn>(cpu_uav_heap, 0x48)(cpu_uav_heap);

            struct FmtCase {
                DXGI_FORMAT guest_fmt;
                DXGI_FORMAT expected_native;
            } cases[3] = {
                {DXGI_FORMAT_R9G9B9E5_SHAREDEXP, DXGI_FORMAT_R16G16B16A16_FLOAT},
                {DXGI_FORMAT_B5G5R5A1_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM},
                {DXGI_FORMAT_B4G4R4A4_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM},
            };

            for (UINT i = 0u; i < 3u; ++i) {
                D3D12_RESOURCE_DESC1 d1{};
                d1.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                d1.Width = 64ULL;
                d1.Height = 64u;
                d1.DepthOrArraySize = 1u;
                d1.MipLevels = 1u;
                d1.Format = cases[i].guest_fmt;
                d1.SampleDesc = {1u, 0u};
                d1.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

                D3D12_RESOURCE_DESC d0{};
                d0.Dimension = d1.Dimension;
                d0.Width = d1.Width;
                d0.Height = d1.Height;
                d0.DepthOrArraySize = d1.DepthOrArraySize;
                d0.MipLevels = d1.MipLevels;
                d0.Format = d1.Format;
                d0.SampleDesc = d1.SampleDesc;
                d0.Flags = d1.Flags;
                D3D12_RESOURCE_ALLOCATION_INFO guest_ai{};
                (void)Vtbl<GetAllocInfoFn>(dev, 0xC8)(dev, &guest_ai, 0u, 1u, &d0);

                void* xr = nullptr;
                const HRESULT hr = Vtbl<CreatePlacedXFn>(dev, 0x428)(
                    dev, 0ULL, &d1, 0u, nullptr, xsx::d3d::kIidID3D12Resource, &xr);
                ID3D12Resource* nat = xr ? diag->UnwrapResourceNative(xr) : nullptr;
                if (FAILED(hr) || !xr || !nat || nat->GetDesc().Format != cases[i].expected_native ||
                    guest_ai.SizeInBytes == UINT64_MAX) {
                    std::fprintf(stderr, "[FAIL] M4.B format %u promote failed (hr=0x%08lX nat_fmt=%u exp=%u)\n",
                                 static_cast<unsigned>(cases[i].guest_fmt), static_cast<unsigned long>(hr),
                                 nat ? static_cast<unsigned>(nat->GetDesc().Format) : 0u,
                                 static_cast<unsigned>(cases[i].expected_native));
                    ok = false;
                } else {
                    Vtbl<CreateRtvFn>(dev, 0xA0)(dev, xr, nullptr, rtv0 + static_cast<std::uint64_t>(i) * rtv_incr);
                    Vtbl<CreateUavFn>(dev, 0x98)(dev, xr, nullptr, nullptr, cbv0 + static_cast<std::uint64_t>(i * 2u) * cbv_incr);
                    Vtbl<CreateSrvFn>(dev, 0x90)(dev, xr, nullptr, cbv0 + static_cast<std::uint64_t>(i * 2u + 1u) * cbv_incr);
                    if (diag->GetNativeDevice()->GetDeviceRemovedReason() != S_OK) {
                        std::fprintf(stderr, "[FAIL] M4.B views caused device removal on fmt %u\n",
                                     static_cast<unsigned>(cases[i].guest_fmt));
                        ok = false;
                    }
                }
                if (xr) Vtbl<RelFn>(xr, 0x10)(xr);
            }
            if (ok) {
                std::printf("[PASS] M4.B RTV+UAV format promotion (67->10, 86/115->28) verified\n");
            }
            Vtbl<RelFn>(rtv_heap, 0x10)(rtv_heap);
            Vtbl<RelFn>(cpu_uav_heap, 0x10)(cpu_uav_heap);
        }
    }

    // Helper lambdas shared between M4.C and M4.D
    auto append_u32 = [](std::vector<std::uint8_t>& v, std::uint32_t x) {
        const std::size_t o = v.size();
        v.resize(o + 4u);
        std::memcpy(v.data() + o, &x, 4u);
    };
    auto make_spilled_fspx_dxbc = [&](const std::vector<std::uint32_t>& isa,
                                      std::uint16_t tx, std::uint16_t ty, std::uint16_t tz,
                                      std::uint32_t const_dwords) -> std::vector<std::uint8_t> {
        std::vector<std::uint8_t> pkt(28u, 0u);
        std::memcpy(pkt.data() + 12u, &tx, 2u);
        std::memcpy(pkt.data() + 14u, &ty, 2u);
        std::memcpy(pkt.data() + 16u, &tz, 2u);
        const std::uint32_t rsrc1 = 1u;
        const std::uint32_t rsrc2 = (2u << 1) | (1u << 7); // user_sgprs=2, tgid_x=1
        std::memcpy(pkt.data() + 20u, &rsrc1, 4u);
        std::memcpy(pkt.data() + 24u, &rsrc2, 4u);

        std::vector<std::uint8_t> kind7;
        append_u32(kind7, 0x403u);
        append_u32(kind7, 0x18u + 64u - 0x14u);
        append_u32(kind7, static_cast<std::uint32_t>(isa.size()));
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0x40u);
        append_u32(kind7, 0x41u);
        append_u32(kind7, 0x002u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, (16u << 8) | const_dwords);
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0x43u);
        for (int k = 0; k < 7; ++k) append_u32(kind7, 0u);

        std::vector<std::uint8_t> code_bytes(isa.size() * 4u);
        std::memcpy(code_bytes.data(), isa.data(), code_bytes.size());

        std::vector<std::uint8_t> fspx;
        fspx.insert(fspx.end(), {'F', 'S', 'P', 'X'});
        append_u32(fspx, 1u);
        append_u32(fspx, 3u);
        append_u32(fspx, 0u);
        const std::uint32_t off0 = 16u + 48u;
        const std::uint32_t off1 = off0 + static_cast<std::uint32_t>(pkt.size());
        const std::uint32_t off2 = off1 + static_cast<std::uint32_t>(code_bytes.size());
        const std::uint32_t tbl[12] = {
            0u, off0, static_cast<std::uint32_t>(pkt.size()), 0u,
            6u, off1, static_cast<std::uint32_t>(code_bytes.size()), 0u,
            7u, off2, static_cast<std::uint32_t>(kind7.size()), 0u,
        };
        for (std::uint32_t w : tbl) append_u32(fspx, w);
        fspx.insert(fspx.end(), pkt.begin(), pkt.end());
        fspx.insert(fspx.end(), code_bytes.begin(), code_bytes.end());
        fspx.insert(fspx.end(), kind7.begin(), kind7.end());
        const std::uint32_t flen = static_cast<std::uint32_t>(fspx.size());
        std::memcpy(fspx.data() + 12u, &flen, 4u);

        std::vector<std::uint8_t> psv0(60u, 0u);
        const std::uint32_t isz = 52u;
        std::memcpy(psv0.data(), &isz, 4u);
        psv0[4u + 24u] = 5u;
        const std::uint32_t tx32 = tx, ty32 = ty, tz32 = tz;
        std::memcpy(psv0.data() + 4u + 0x24u, &tx32, 4u);
        std::memcpy(psv0.data() + 4u + 0x28u, &ty32, 4u);
        std::memcpy(psv0.data() + 4u + 0x2Cu, &tz32, 4u);

        std::vector<std::uint8_t> dxbc;
        const std::uint32_t c0 = 40u;
        const std::uint32_t c1 = c0 + 8u + static_cast<std::uint32_t>(psv0.size());
        const std::uint32_t tot = c1 + 8u + flen;
        dxbc.insert(dxbc.end(), {'D', 'X', 'B', 'C'});
        for (int i = 0; i < 4; ++i) append_u32(dxbc, 0u);
        append_u32(dxbc, 1u);
        append_u32(dxbc, tot);
        append_u32(dxbc, 2u);
        append_u32(dxbc, c0);
        append_u32(dxbc, c1);
        dxbc.insert(dxbc.end(), {'P', 'S', 'V', '0'});
        append_u32(dxbc, static_cast<std::uint32_t>(psv0.size()));
        dxbc.insert(dxbc.end(), psv0.begin(), psv0.end());
        dxbc.insert(dxbc.end(), {'A', 'C', 'C', 'C'});
        append_u32(dxbc, flen);
        dxbc.insert(dxbc.end(), fspx.begin(), fspx.end());
        return dxbc;
    };

    HMODULE h_d3d12_xs = GetModuleHandleW(L"d3d12_xs.dll");
    auto p_ser_v = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**)>(
        h_d3d12_xs ? GetProcAddress(h_d3d12_xs, "D3D12SerializeVersionedRootSignature") : nullptr);

    // C. ExecuteIndirect compute >65,535 groups (70,000 groups) + RootConstant preservation + b998 unfold
    // D. Multi-alias physical 64-KiB page GPU sharing across alias_a and alias_b
    if (ok && p_ser_v) {
        D3D12_ROOT_PARAMETER1 rp0{};
        rp0.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp0.Constants = {0u, 0u, 20u};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
        vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        vrs.Desc_1_1.NumParameters = 1u;
        vrs.Desc_1_1.pParameters = &rp0;
        ID3DBlob* rs_blob = nullptr;
        ID3D12RootSignature* rs = nullptr;
        if (FAILED(p_ser_v(&vrs, &rs_blob, nullptr)) || !rs_blob ||
            FAILED(Vtbl<CreateRsFn>(dev, 0x80)(dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                               __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&rs)))) {
            ok = false;
        }
        if (rs_blob) rs_blob->Release();

        // Shader ISA for ExecuteIndirect test:
        //   s_load_dwordx4 s[4:7], s[0:1], 0  (s[4:5] = dst_ptr, s6 = root_magic)
        //   v_cmpx_eq_u32 vcc, 0, v0          (only v0 == 0 writes per workgroup)
        //   v_mov_b32 v2, s2                  (v2 = unfolded gid.x)
        //   v_lshlrev_b32 v3, 2, v2           (v3 = gid.x * 4)
        //   v_add_nc_u32 v4, s6, v2           (v4 = root_magic + gid.x)
        //   global_store_dword v3, v4, s[4:5]
        //   s_endpgm
        const std::vector<std::uint32_t> ind_isa = {
            (0x3Du << 26) | (2u << 18) | (4u << 6) | 0u, (0x7Du << 25),
            (0x3Eu << 25) | (210u << 17) | (0u << 9) | 128u,
            (0x3Fu << 25) | (2u << 17) | (1u << 9) | 2u,
            EncVop2(26u, 3u, 2u, 130u),
            EncVop2(37u, 4u, 2u, 6u),
            (0x37u << 26) | (28u << 18) | (2u << 14), (4u << 16) | (4u << 8) | 3u,
            EncSopp(1u, 0),
        };
        const auto ind_dxbc = make_spilled_fspx_dxbc(ind_isa, 64u, 1u, 1u, 20u);

        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = rs;
        cd.CS = {ind_dxbc.data(), ind_dxbc.size()};

        D3D12_INDIRECT_ARGUMENT_DESC arg_desc{};
        arg_desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sig_desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1u, &arg_desc, 0u};

        void* pso = nullptr;
        ID3D12CommandSignature* cmd_sig = nullptr;
        void* q = nullptr;
        void* alloc = nullptr;
        void* cl = nullptr;
        ID3D12Fence* gate = nullptr;
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};

        if (ok && rs &&
            SUCCEEDED(Vtbl<CreateCsPsoFn>(dev, 0x58)(dev, &cd, xsx::d3d::kIidID3D12PipelineState, &pso)) && pso &&
            SUCCEEDED(Vtbl<CreateCmdSigFn>(dev, 0x148)(dev, &sig_desc, nullptr, IID_PPV_ARGS(&cmd_sig))) && cmd_sig &&
            SUCCEEDED(Vtbl<CreateQFn>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &q)) && q &&
            SUCCEEDED(Vtbl<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc)) && alloc &&
            SUCCEEDED(Vtbl<CreateClFn>(dev, 0x60)(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                  xsx::d3d::kIidID3D12GraphicsCommandList, &cl)) && cl &&
            SUCCEEDED(Vtbl<CreateFenceFn>(dev, 0x120)(dev, 0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) && gate) {

            // Allocate 5 physical pages for 320 KiB indirect result buffer + 1 page for multi-alias physical test
            std::uintptr_t pfn_cnt = 6u;
            std::uintptr_t pfns[6]{};
            if (!fn_alloc_phys(0u, &pfn_cnt, pfns) || pfn_cnt != 6u) {
                ok = false;
            } else {
                auto* out_ptr = static_cast<std::uint32_t*>(fn_valloc(nullptr, 5u * 65536u, 0x20402000u, 0x21u, 0x2004u));
                auto* alias_a = static_cast<std::uint32_t*>(fn_valloc(nullptr, 65536u, 0x20402000u, 0x21u, 0x2004u));
                auto* alias_b = static_cast<std::uint32_t*>(fn_valloc(nullptr, 65536u, 0x20402000u, 0x21u, 0x2004u));
                if (!out_ptr || !alias_a || !alias_b ||
                    fn_map_phys(out_ptr, 5u, &pfns[0]) != out_ptr ||
                    fn_map_phys(alias_a, 1u, &pfns[5]) != alias_a ||
                    fn_map_phys(alias_b, 1u, &pfns[5]) != alias_b) {
                    ok = false;
                } else {
                    std::memset(out_ptr, 0, 5u * 65536u);
                    // Register the 320-KiB result range as a placed guest buffer (as the title does), so the
                    // VA directory covers all five 64-KiB pages even when their PFNs are not contiguous.
                    constexpr UINT64 kOutBytes = 5ULL * 65536ULL;
                    void* out_res = nullptr;
                    void* out_rb = nullptr;
                    {
                        D3D12_RESOURCE_DESC1 out_d1{};
                        out_d1.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                        out_d1.Width = kOutBytes;
                        out_d1.Height = 1u;
                        out_d1.DepthOrArraySize = 1u;
                        out_d1.MipLevels = 1u;
                        out_d1.SampleDesc = {1u, 0u};
                        out_d1.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        out_d1.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                        D3D12_HEAP_PROPERTIES out_rb_hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                        D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                        D3D12_RESOURCE_DESC out_rb_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, kOutBytes, 1u, 1u, 1u,
                                                      DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                                      D3D12_RESOURCE_FLAG_NONE};
                        if (FAILED(Vtbl<CreatePlacedXFn>(dev, 0x428)(
                                dev, reinterpret_cast<std::uint64_t>(out_ptr), &out_d1, 0u, nullptr,
                                xsx::d3d::kIidID3D12Resource, &out_res)) || !out_res ||
                            FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &out_rb_hp, D3D12_HEAP_FLAG_NONE, &out_rb_rd,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 xsx::d3d::kIidID3D12Resource, &out_rb)) || !out_rb) {
                            std::fprintf(stderr, "[FAIL] M4.C result buffer setup failed\n");
                            ok = false;
                        }
                    }
                    // Indirect args buffer (UPLOAD) holding {70000, 1, 1}
                    D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_HEAP_PROPERTIES rb_hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN,
                                                D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
                    D3D12_RESOURCE_DESC args_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, 256ULL, 1u, 1u, 1u,
                                                DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                                D3D12_RESOURCE_FLAG_NONE};
                    void* args_res = nullptr;
                    if (FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &up_hp, D3D12_HEAP_FLAG_NONE, &args_rd,
                                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                             xsx::d3d::kIidID3D12Resource, &args_res)) || !args_res) {
                        ok = false;
                    } else {
                        void* amap = nullptr;
                        if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(args_res, 0x40)(
                                args_res, 0u, nullptr, &amap)) && amap) {
                            const D3D12_DISPATCH_ARGUMENTS da{70000u, 1u, 1u};
                            std::memcpy(amap, &da, sizeof(da));
                            Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(args_res, 0x48)(args_res, 0u, nullptr);
                        }

                        const std::uint64_t out_va = reinterpret_cast<std::uint64_t>(out_ptr);
                        std::uint32_t rc[20]{};
                        rc[0] = static_cast<std::uint32_t>(out_va & 0xFFFFFFFFULL);
                        rc[1] = static_cast<std::uint32_t>(out_va >> 32);
                        rc[2] = 0x55AA0000u;

                        if (cbv_heap_1m) {
                            void* heaps1m[1] = {cbv_heap_1m};
                            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 1u, heaps1m);
                        }
                        Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, rs);
                        Vtbl<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, pso);
                        Vtbl<void(WINAPI*)(void*, UINT, UINT, const void*, UINT)>(cl, 0x138)(cl, 0u, 20u, rc, 0u);
                        Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(cl, 0x1E8)(
                            cl, cmd_sig, 1u, args_res, 0ULL, nullptr, 0ULL);
                        if (out_res && out_rb) {
                            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(
                                cl, out_rb, 0ULL, out_res, 0ULL, kOutBytes);
                        }

                        // Also test multi-alias placed buffers sharing pfn[5]
                        D3D12_RESOURCE_DESC1 buf1{};
                        buf1.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                        buf1.Width = 65536ULL;
                        buf1.Height = 1u;
                        buf1.DepthOrArraySize = 1u;
                        buf1.MipLevels = 1u;
                        buf1.SampleDesc = {1u, 0u};
                        buf1.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                        buf1.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

                        void* res_a = nullptr;
                        void* res_b = nullptr;
                        void* src_up = nullptr;
                        void* dst_rb = nullptr;
                        D3D12_RESOURCE_DESC small_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, 256ULL, 1u, 1u, 1u,
                                                     DXGI_FORMAT_UNKNOWN, {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
                                                     D3D12_RESOURCE_FLAG_NONE};
                        if (FAILED(Vtbl<CreatePlacedXFn>(dev, 0x428)(
                                dev, reinterpret_cast<std::uint64_t>(alias_a), &buf1, 0u, nullptr,
                                xsx::d3d::kIidID3D12Resource, &res_a)) ||
                            FAILED(Vtbl<CreatePlacedXFn>(dev, 0x428)(
                                dev, reinterpret_cast<std::uint64_t>(alias_b), &buf1, 0u, nullptr,
                                xsx::d3d::kIidID3D12Resource, &res_b)) ||
                            FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &up_hp, D3D12_HEAP_FLAG_NONE, &small_rd,
                                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                                 xsx::d3d::kIidID3D12Resource, &src_up)) ||
                            FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &rb_hp, D3D12_HEAP_FLAG_NONE, &small_rd,
                                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                                 xsx::d3d::kIidID3D12Resource, &dst_rb))) {
                            ok = false;
                        } else {
                            // Verify native backing pointer identity and end-to-end GPU visibility across aliases
                            ID3D12Resource* nat_a = diag->UnwrapResourceNative(res_a);
                            ID3D12Resource* nat_b = diag->UnwrapResourceNative(res_b);
                            if (!nat_a || nat_a != nat_b) {
                                std::fprintf(stderr, "[FAIL] M4.D alias_a (%p) != alias_b (%p)\n", nat_a, nat_b);
                                ok = false;
                            }
                            void* umap = nullptr;
                            if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(src_up, 0x40)(
                                    src_up, 0u, nullptr, &umap)) && umap) {
                                const std::uint32_t magic = 0xCAFE7788u;
                                std::memcpy(umap, &magic, sizeof(magic));
                                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(src_up, 0x48)(src_up, 0u, nullptr);
                            }
                            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(
                                cl, res_a, 0ULL, src_up, 0ULL, 4ULL);
                            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(
                                cl, dst_rb, 0ULL, res_b, 0ULL, 4ULL);
                        }

                        Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
                        void* lists[1] = {cl};
                        Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, lists);
                        Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(q, 0x80)(q, gate, 1ULL);
                        gate->SetEventOnCompletion(1ULL, nullptr);

                        // Also copy back out_ptr via Readback? Note EnsureGuestVaDirBacked uses CreateGpuBackingBuffer if supported,
                        // or DEFAULT committed buffer if not; read back via CopyBufferRegion OR CreateGpuBackingBuffer!
                        // Check alias_a -> alias_b readback first, and read out_ptr via ResolveResourceFromGpuVa if not UMA!
                        std::uint32_t rb_magic = 0u;
                        if (dst_rb) {
                            void* rmap = nullptr;
                            const D3D12_RANGE rr{0u, 4u};
                            if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(dst_rb, 0x40)(
                                    dst_rb, 0u, &rr, &rmap)) && rmap) {
                                std::memcpy(&rb_magic, rmap, sizeof(rb_magic));
                                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(dst_rb, 0x48)(dst_rb, 0u, nullptr);
                            }
                        }
                        if (rb_magic != 0xCAFE7788u) {
                            std::fprintf(stderr, "[FAIL] M4.D multi-alias GPU readback got 0x%08X\n", rb_magic);
                            ok = false;
                        } else {
                            std::printf("[PASS] M4.D Multi-alias 64-KiB PFN GPU sharing verified\n");
                        }

                        // Check Indirect >65,535 output through the wrapper readback copy recorded after the dispatch
                        if (ok) {
                            std::vector<std::uint32_t> got(static_cast<std::size_t>(kOutBytes / 4u), 0u);
                            void* rmap = nullptr;
                            const D3D12_RANGE all_r{0u, static_cast<SIZE_T>(kOutBytes)};
                            if (out_rb && SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(out_rb, 0x40)(
                                    out_rb, 0u, &all_r, &rmap)) && rmap) {
                                std::memcpy(got.data(), rmap, static_cast<std::size_t>(kOutBytes));
                                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(out_rb, 0x48)(out_rb, 0u, nullptr);
                            }
                            UINT first_bad = UINT_MAX;
                            for (UINT g = 0u; g < 70000u; ++g) {
                                if (got[g] != 0x55AA0000u + g) { first_bad = g; break; }
                            }
                            if (first_bad != UINT_MAX || got[70000] != 0u ||
                                diag->GetNativeDevice()->GetDeviceRemovedReason() != S_OK) {
                                std::fprintf(stderr,
                                             "[FAIL] M4.C ExecuteIndirect >65535 fold check: first_bad=%u [1]=0x%08X [16384]=0x%08X [32768]=0x%08X [69999]=0x%08X [70000]=0x%08X removed=0x%08lX\n",
                                             first_bad, got[1], got[16384], got[32768], got[69999], got[70000],
                                             static_cast<unsigned long>(diag->GetNativeDevice()->GetDeviceRemovedReason()));
                                ok = false;
                            } else {
                                std::printf("[PASS] M4.C ExecuteIndirect compute >65535 (70,000 groups) + RootConstant preservation verified\n");
                            }
                        }

                        if (res_a) Vtbl<RelFn>(res_a, 0x10)(res_a);
                        if (res_b) Vtbl<RelFn>(res_b, 0x10)(res_b);
                        if (src_up) Vtbl<RelFn>(src_up, 0x10)(src_up);
                        if (dst_rb) Vtbl<RelFn>(dst_rb, 0x10)(dst_rb);
                        Vtbl<RelFn>(args_res, 0x10)(args_res);
                    }
                    if (out_res) Vtbl<RelFn>(out_res, 0x10)(out_res);
                    if (out_rb) Vtbl<RelFn>(out_rb, 0x10)(out_rb);
                    fn_map_phys(out_ptr, 5u, nullptr);
                    fn_map_phys(alias_a, 1u, nullptr);
                    fn_map_phys(alias_b, 1u, nullptr);
                }
                (void)fn_free_phys(6u, pfns);
            }
        } else {
            ok = false;
        }
        if (gate) gate->Release();
        if (cl) Vtbl<RelFn>(cl, 0x10)(cl);
        if (alloc) Vtbl<RelFn>(alloc, 0x10)(alloc);
        if (q) Vtbl<RelFn>(q, 0x10)(q);
        if (cmd_sig) cmd_sig->Release();
        if (pso) Vtbl<RelFn>(pso, 0x10)(pso);
        if (rs) rs->Release();
    }

    if (cbv_heap_1m) Vtbl<RelFn>(cbv_heap_1m, 0x10)(cbv_heap_1m);
    if (placed_1m_mem) VirtualFree(placed_1m_mem, 0u, MEM_RELEASE);
    diag->SetAllowGameRootSignatures(false);
    diag->Release();
    Vtbl<RelFn>(dev, 0x10)(dev);
    return ok;
}

bool TestMilestone5LooseFspxScopeAndAsyncIndirect() {
    struct EnvRestore {
        std::wstring aliases;
        std::wstring stop;
        bool had_aliases{};
        bool had_stop{};
        EnvRestore() {
            wchar_t buf[256]{};
            DWORD n = GetEnvironmentVariableW(L"XSX_COMPUTE_BUFFER_ALIASES", buf, 256u);
            if (n > 0u && n < 256u) { had_aliases = true; aliases.assign(buf, n); }
            n = GetEnvironmentVariableW(L"XSX_STOP_BEFORE_TRACED_SUBMIT", buf, 256u);
            if (n > 0u && n < 256u) { had_stop = true; stop.assign(buf, n); }
            SetEnvironmentVariableW(L"XSX_COMPUTE_BUFFER_ALIASES", L"auto");
            SetEnvironmentVariableW(L"XSX_STOP_BEFORE_TRACED_SUBMIT", L"1");
        }
        ~EnvRestore() {
            SetEnvironmentVariableW(L"XSX_COMPUTE_BUFFER_ALIASES", had_aliases ? aliases.c_str() : nullptr);
            SetEnvironmentVariableW(L"XSX_STOP_BEFORE_TRACED_SUBMIT", had_stop ? stop.c_str() : nullptr);
        }
    } env_guard;

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        return false;
    }

    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    using RelFn = ULONG(WINAPI*)(void*);
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, void*, void*, REFIID, void**);
    using CreateFenceFn = HRESULT(WINAPI*)(void*, UINT64, D3D12_FENCE_FLAGS, REFIID, void**);
    using CreateRsFn = HRESULT(WINAPI*)(void*, UINT, const void*, SIZE_T, REFIID, void**);
    using DeserPsoFn = HRESULT(WINAPI*)(void*, const void*, REFIID, void**);
    using CreateHeapFn = HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using GetIncrFn = UINT(WINAPI*)(void*, D3D12_DESCRIPTOR_HEAP_TYPE);
    using CreateUavFn = void(WINAPI*)(void*, void*, void*, const D3D12_UNORDERED_ACCESS_VIEW_DESC*, std::uint64_t);
    using HeapGetStartFn = std::uint64_t(WINAPI*)(void*);
    using CreateCmdSigFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_SIGNATURE_DESC*, ID3D12RootSignature*, REFIID, void**);
    using CreateCommFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*,
                                          D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    if (FAILED(Vtbl<QiFn>(dev, 0x00)(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) || !diag) {
        Vtbl<RelFn>(dev, 0x10)(dev);
        return false;
    }
    diag->SetAllowGameRootSignatures(true);
    diag->SetForceAsyncPsoMode(true);
    diag->SetComputeAliasModeOverride(1);

    bool ok = true;
    constexpr UINT kPlacedSlots1M = 1000000u;
    constexpr SIZE_T kPlacedBytes1M = static_cast<SIZE_T>(kPlacedSlots1M) * 32ULL;
    void* placed_1m_mem = VirtualAlloc(nullptr, kPlacedBytes1M, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    void* cbv_heap_1m = nullptr;
    void* cpu_uav_heap = nullptr;
    {
        struct PlacedHeapDescExt {
            D3D12_DESCRIPTOR_HEAP_DESC base;
            std::uint64_t placed_ptr;
            std::uint64_t placed_size;
        } ext_hd{};
        ext_hd.base = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kPlacedSlots1M, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
        ext_hd.placed_ptr = reinterpret_cast<std::uint64_t>(placed_1m_mem);
        ext_hd.placed_size = kPlacedBytes1M;
        D3D12_DESCRIPTOR_HEAP_DESC cpu_hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4u, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0u};
        if (!placed_1m_mem ||
            FAILED(Vtbl<CreateHeapFn>(dev, 0x70)(dev, &ext_hd.base, xsx::d3d::kIidID3D12DescriptorHeap, &cbv_heap_1m)) || !cbv_heap_1m ||
            FAILED(Vtbl<CreateHeapFn>(dev, 0x70)(dev, &cpu_hd, xsx::d3d::kIidID3D12DescriptorHeap, &cpu_uav_heap)) || !cpu_uav_heap) {
            ok = false;
        }
    }

    HMODULE h_d3d12_xs = GetModuleHandleW(L"d3d12_xs.dll");
    auto p_ser_v = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**)>(
        h_d3d12_xs ? GetProcAddress(h_d3d12_xs, "D3D12SerializeVersionedRootSignature") : nullptr);

    ID3D12RootSignature* rs = nullptr;
    void* lpso = nullptr;
    ID3D12CommandSignature* cmd_sig = nullptr;
    void* q = nullptr;
    void* alloc = nullptr;
    void* cl = nullptr;
    ID3D12Fence* gate = nullptr;
    void* out_res = nullptr;
    void* args_res = nullptr;
    void* out_rb = nullptr;

    if (ok && p_ser_v) {
        D3D12_ROOT_PARAMETER1 rp0{};
        rp0.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        rp0.Descriptor = {0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_NONE};
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrs{};
        vrs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        vrs.Desc_1_1.NumParameters = 1u;
        vrs.Desc_1_1.pParameters = &rp0;
        ID3DBlob* rs_blob = nullptr;
        if (FAILED(p_ser_v(&vrs, &rs_blob, nullptr)) || !rs_blob ||
            FAILED(Vtbl<CreateRsFn>(dev, 0x80)(dev, 0u, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(),
                                               __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(&rs)))) {
            ok = false;
        }
        if (rs_blob) rs_blob->Release();

        std::uint8_t loose_pkt[28]{};
        const std::uint16_t t16 = 64u, one16 = 1u;
        std::memcpy(loose_pkt + 12u, &t16, 2u);
        std::memcpy(loose_pkt + 14u, &one16, 2u);
        std::memcpy(loose_pkt + 16u, &one16, 2u);
        const std::uint32_t rsrc1 = 1u;
        const std::uint32_t rsrc2 = (2u << 1) | (1u << 7); // user_sgprs=2 (u0 s[0:1]), tgid_x=1
        std::memcpy(loose_pkt + 20u, &rsrc1, 4u);
        std::memcpy(loose_pkt + 24u, &rsrc2, 4u);

        // Writes 0x51500042u at dword 0 of RootUAV u0 (s[0:1]) with zero MIMG instructions and zero root tables.
        const std::uint32_t loose_isa[] = {
            (0x3Eu << 25) | (210u << 17) | (0u << 9) | 128u,          // v_cmpx_eq_u32 vcc, 0, v0
            (0x3Fu << 25) | (1u << 17) | (1u << 9) | 128u,           // v_mov_b32 v1, 0
            (0x3Fu << 25) | (2u << 17) | (1u << 9) | 255u,           // v_mov_b32 v2, 0x51500042
            0x51500042u,
            (0x37u << 26) | (28u << 18) | (2u << 14),                // global_store_dword v1, v2, s[0:1]
            (0u << 16) | (2u << 8) | 1u,
            EncSopp(1u, 0),                                          // s_endpgm
        };
        auto append_u32 = [](std::vector<std::uint8_t>& v, std::uint32_t x) {
            const std::size_t o = v.size();
            v.resize(o + 4u);
            std::memcpy(v.data() + o, &x, 4u);
        };
        std::vector<std::uint8_t> kind7;
        append_u32(kind7, 0x403u);
        append_u32(kind7, 0x18u + 64u - 0x14u);
        append_u32(kind7, static_cast<std::uint32_t>(sizeof(loose_isa) / sizeof(loose_isa[0])));
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0x40u);
        // 0x41 record: RootUAV u0 (rclass=0x103) at root_idx=0, sgpr=0, desc_dwords=2
        append_u32(kind7, 0x41u);
        append_u32(kind7, 0x103u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        append_u32(kind7, (0u << 16) | (0u << 8) | 2u);
        append_u32(kind7, 0u);
        append_u32(kind7, 0u);
        // 0x43 footer
        append_u32(kind7, 0x43u);
        for (int k = 0; k < 7; ++k) append_u32(kind7, 0u);

        const std::uint64_t ldesc[9] = {
            reinterpret_cast<std::uint64_t>(rs),
            reinterpret_cast<std::uint64_t>(loose_pkt), sizeof(loose_pkt),
            0ULL, 0ULL,
            reinterpret_cast<std::uint64_t>(loose_isa), sizeof(loose_isa),
            reinterpret_cast<std::uint64_t>(kind7.data()), kind7.size(),
        };

        D3D12_INDIRECT_ARGUMENT_DESC arg_desc{};
        arg_desc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
        D3D12_COMMAND_SIGNATURE_DESC sig_desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1u, &arg_desc, 0u};
        D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
        D3D12_HEAP_PROPERTIES def_hp{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES up_hp{D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_HEAP_PROPERTIES rb_hp{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
        D3D12_RESOURCE_DESC uav_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, 256ULL, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
                                   {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
        D3D12_RESOURCE_DESC plain_rd{D3D12_RESOURCE_DIMENSION_BUFFER, 0ULL, 256ULL, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN,
                                     {1u, 0u}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};

        if (!rs ||
            FAILED(Vtbl<DeserPsoFn>(dev, 0x218)(dev, ldesc, xsx::d3d::kIidID3D12PipelineState, &lpso)) || !lpso ||
            FAILED(Vtbl<CreateCmdSigFn>(dev, 0x148)(dev, &sig_desc, nullptr, IID_PPV_ARGS(&cmd_sig))) || !cmd_sig ||
            FAILED(Vtbl<CreateQFn>(dev, 0x40)(dev, &qd, xsx::d3d::kIidID3D12CommandQueue, &q)) || !q ||
            FAILED(Vtbl<CreateAllocFn>(dev, 0x48)(dev, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), &alloc)) || !alloc ||
            FAILED(Vtbl<CreateClFn>(dev, 0x60)(dev, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, nullptr,
                                                  xsx::d3d::kIidID3D12GraphicsCommandList, &cl)) || !cl ||
            FAILED(Vtbl<CreateFenceFn>(dev, 0x120)(dev, 0ULL, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate))) || !gate ||
            FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &def_hp, D3D12_HEAP_FLAG_NONE, &uav_rd,
                                                 D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                 xsx::d3d::kIidID3D12Resource, &out_res)) || !out_res ||
            FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &up_hp, D3D12_HEAP_FLAG_NONE, &plain_rd,
                                                 D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                 xsx::d3d::kIidID3D12Resource, &args_res)) || !args_res ||
            FAILED(Vtbl<CreateCommFn>(dev, 0xD8)(dev, &rb_hp, D3D12_HEAP_FLAG_NONE, &plain_rd,
                                                 D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                 xsx::d3d::kIidID3D12Resource, &out_rb)) || !out_rb) {
            ok = false;
        } else {
            void* amap = nullptr;
            if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(args_res, 0x40)(
                    args_res, 0u, nullptr, &amap)) && amap) {
                const D3D12_DISPATCH_ARGUMENTS da{1u, 1u, 1u};
                std::memcpy(amap, &da, sizeof(da));
                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(args_res, 0x48)(args_res, 0u, nullptr);
            }

            const UINT cbv_incr = Vtbl<GetIncrFn>(dev, 0x78)(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            const std::uint64_t placed_cpu0 = Vtbl<HeapGetStartFn>(cbv_heap_1m, 0x48)(cbv_heap_1m);
            const std::uint64_t gpu0 = Vtbl<HeapGetStartFn>(cbv_heap_1m, 0x50)(cbv_heap_1m);
            const std::uint64_t cpu_uav0 = Vtbl<HeapGetStartFn>(cpu_uav_heap, 0x48)(cpu_uav_heap);

            D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
            uav_desc.Format = DXGI_FORMAT_R32_UINT;
            uav_desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav_desc.Buffer = {0ULL, 64u, 0u, 0ULL, D3D12_BUFFER_UAV_FLAG_NONE};
            Vtbl<CreateUavFn>(dev, 0x98)(dev, out_res, nullptr, &uav_desc, placed_cpu0 + 5ULL * 32ULL);
            Vtbl<CreateUavFn>(dev, 0x98)(dev, out_res, nullptr, &uav_desc, cpu_uav0);

            const D3D12_GPU_VIRTUAL_ADDRESS out_va = Vtbl<D3D12_GPU_VIRTUAL_ADDRESS(WINAPI*)(void*)>(out_res, 0x58)(out_res);
            diag->ResetPlacedHeapWatchTelemetry();

            void* heaps[1] = {cbv_heap_1m};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(cl, 0x100)(cl, 1u, heaps);
            const UINT clear_vals[4]{0x11223344u, 0x11223344u, 0x11223344u, 0x11223344u};
            Vtbl<void(WINAPI*)(void*, std::uint64_t, std::uint64_t, void*, const UINT*, UINT, const D3D12_RECT*)>(
                cl, 0x1A8)(cl, gpu0 + 5ULL * cbv_incr, cpu_uav0, out_res, clear_vals, 0u, nullptr);

            // Intentionally do NOT call WaitForAsyncPsoIdle() before binding and dispatching via ExecuteIndirect.
            Vtbl<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl, 0x108)(cl, rs);
            Vtbl<void(WINAPI*)(void*, void*)>(cl, 0xC8)(cl, lpso);
            Vtbl<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl, 0x168)(cl, 0u, out_va);
            Vtbl<void(WINAPI*)(void*, ID3D12CommandSignature*, UINT, void*, UINT64, void*, UINT64)>(cl, 0x1E8)(
                cl, cmd_sig, 1u, args_res, 0ULL, nullptr, 0ULL);
            Vtbl<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl, 0x78)(
                cl, out_rb, 0ULL, out_res, 0ULL, 256ULL);

            const HRESULT close_hr = Vtbl<HRESULT(WINAPI*)(void*)>(cl, 0x48)(cl);
            void* lists[1] = {cl};
            Vtbl<void(WINAPI*)(void*, UINT, void* const*)>(q, 0x50)(q, 1u, lists);
            Vtbl<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(q, 0x80)(q, gate, 1ULL);
            gate->SetEventOnCompletion(1ULL, nullptr);

            std::uint32_t got[4]{};
            void* rmap = nullptr;
            const D3D12_RANGE rr{0u, sizeof(got)};
            if (SUCCEEDED(Vtbl<HRESULT(WINAPI*)(void*, UINT, const D3D12_RANGE*, void**)>(out_rb, 0x40)(
                    out_rb, 0u, &rr, &rmap)) && rmap) {
                std::memcpy(got, rmap, sizeof(got));
                Vtbl<void(WINAPI*)(void*, UINT, const D3D12_RANGE*)>(out_rb, 0x48)(out_rb, 0u, nullptr);
            }

            xsx::d3d::XsxPlacedHeapWatchTelemetry watch_tel{};
            (void)diag->GetPlacedHeapWatchTelemetry(&watch_tel);
            const HRESULT rem_hr = diag->GetNativeDevice()->GetDeviceRemovedReason();
            if (FAILED(close_hr) || got[0] != 0x51500042u || got[1] != 0x11223344u || rem_hr != S_OK ||
                watch_tel.sync_calls != 0u) {
                std::fprintf(stderr,
                             "[FAIL] M5 Loose FSPX + async ExecuteIndirect check: close=0x%08lX got=[0x%08X, 0x%08X] rem=0x%08lX sync_calls=%llu\n",
                             static_cast<unsigned long>(close_hr), got[0], got[1], static_cast<unsigned long>(rem_hr),
                             static_cast<unsigned long long>(watch_tel.sync_calls));
                ok = false;
            } else {
                std::printf("[PASS] M5 Loose FSPX (+0x218) async ExecuteIndirect + ClearUav slot scope verified (sync_calls=0)\n");
            }
        }
    } else {
        ok = false;
    }

    if (out_rb) Vtbl<RelFn>(out_rb, 0x10)(out_rb);
    if (args_res) Vtbl<RelFn>(args_res, 0x10)(args_res);
    if (out_res) Vtbl<RelFn>(out_res, 0x10)(out_res);
    if (gate) gate->Release();
    if (cl) Vtbl<RelFn>(cl, 0x10)(cl);
    if (alloc) Vtbl<RelFn>(alloc, 0x10)(alloc);
    if (q) Vtbl<RelFn>(q, 0x10)(q);
    if (cmd_sig) cmd_sig->Release();
    if (lpso) Vtbl<RelFn>(lpso, 0x10)(lpso);
    if (rs) rs->Release();
    if (cpu_uav_heap) Vtbl<RelFn>(cpu_uav_heap, 0x10)(cpu_uav_heap);
    if (cbv_heap_1m) Vtbl<RelFn>(cbv_heap_1m, 0x10)(cbv_heap_1m);
    if (placed_1m_mem) VirtualFree(placed_1m_mem, 0u, MEM_RELEASE);
    diag->SetComputeAliasModeOverride(-1);
    diag->SetForceAsyncPsoMode(false);
    diag->SetAllowGameRootSignatures(false);
    diag->Release();
    Vtbl<RelFn>(dev, 0x10)(dev);
    return ok;
}

} // namespace

bool TestPkt22AsyncPsoLibraryAndClzeroPatch(const std::filesystem::path& bin_dir) {
    const auto cache_dir = bin_dir / (L"test_pkt22_cache_" + std::to_wstring(GetCurrentProcessId()));
    if (!TestInRamClzeroAndZenPatch()) return false;
    if (!TestCompilerFingerprintAndSingleFlight(cache_dir)) return false;
    if (!TestAsyncPsoPoolAndPipelineLibrary(cache_dir)) return false;
    if (!TestCorpusBreakableGlassAndLargeMsPsPsos(bin_dir)) return false;
    if (!TestHeaplessVaDirSpillAndDispatchX()) return false;
    if (!TestMilestone4HeapFormatsIndirectAndAliases()) return false;
    if (!TestMilestone5LooseFspxScopeAndAsyncIndirect()) return false;
    return true;
}

} // namespace xsx::shader
