#include "common/logger.h"
#include "test_title_buffer.h"
#include "test_root_signature.h"
#include "common/telemetry.h"
#include "shader/dxbc_container.h"
#include "shader/dxc_compiler.h"
#include "shader/guest_effects.h"
#include "shader/hlsl_emitter.h"
#include "shader/llvm_isa_diff.h"
#include "shader/native_compute_optimizer.h"
#include "shader/rdna2_decoder.h"
#include "shader/shader_cache.h"
#include "shader/shader_corpus.h"
#include "shader/shader_recompiler.h"
#include "shader/ssa_ir.h"
#include "shader/texture_access.h"
#include "shader_diff_oracle_tests.h"
#include "shader_graphics_golden_tests.h"
#include "d3d12_xs_binding_oracle_tests.h"
#include "d3d12_xs_pkt20_tests.h"
#include "d3d12_xs_pkt21_tests.h"
#include "d3d12_xs_pkt22_tests.h"
#include "pkt25_correctness_tests.h"
#include "pkt33_shader_tests.h"
#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <d3d12.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

extern "C" HRESULT WINAPI D3D12XboxCreateDevice(void*, const xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS*, REFIID, void**);

namespace {

using namespace xsx::shader;

// Minimal-Encoder fuer RDNA-2 ISA Testprogramme
constexpr std::uint32_t EncSopk(std::uint32_t op, std::uint32_t sd, std::int16_t simm) {
    return (0xBu << 28) | ((op & 0x1Fu) << 23) | ((sd & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncSopc(std::uint32_t op, std::uint32_t s1, std::uint32_t s0) {
    return (0x17Eu << 23) | ((op & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncSopp(std::uint32_t op, std::int16_t simm) {
    return (0x17Fu << 23) | ((op & 0x7Fu) << 16) | static_cast<std::uint16_t>(simm);
}
constexpr std::uint32_t EncSop2(std::uint32_t op, std::uint32_t sd, std::uint32_t s1, std::uint32_t s0) {
    return (0x2u << 30) | ((op & 0x7Fu) << 23) | ((sd & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
constexpr std::uint32_t EncVop1(std::uint32_t op, std::uint32_t vd, std::uint32_t s0) {
    return (0x3Fu << 25) | ((vd & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (s0 & 0x1FFu);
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
constexpr std::uint32_t EncExp0(std::uint8_t target, std::uint8_t en, bool compr, bool done) {
    return (0x3Eu << 26) | (done ? (1u << 11) : 0u) | (compr ? (1u << 10) : 0u) |
           ((static_cast<std::uint32_t>(target) & 0x3Fu) << 4) | (en & 0xFu);
}
constexpr std::uint32_t EncExp1(std::uint8_t v0, std::uint8_t v1, std::uint8_t v2, std::uint8_t v3) {
    return (static_cast<std::uint32_t>(v3) << 24) | (static_cast<std::uint32_t>(v2) << 16) |
           (static_cast<std::uint32_t>(v1) << 8) | v0;
}

template <typename Inner, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type>
struct alignas(void*) StreamSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Inner inner{};
};

template <typename T>
T VtblCall(void* obj, std::size_t byte_off) {
    auto** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<T>(vtbl[byte_off / sizeof(void*)]);
}

bool WaitQueueGpu(ID3D12Device* nat_dev, ID3D12CommandQueue* nat_q) {
    ID3D12Fence* fence = nullptr;
    if (FAILED(nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || !fence) return false;
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const HRESULT hr = nat_q->Signal(fence, 1);
    if (SUCCEEDED(hr) && fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, 5000);
    }
    if (ev) CloseHandle(ev);
    fence->Release();
    return SUCCEEDED(hr);
}

// Baut einen minimalen DXBC-Container (ISG1 + OSG1 + PSV0 + ACCC/FSPX) fuer VS/PS-Tests
std::vector<std::uint8_t> BuildSyntheticAcccDxbc(ShaderStage stage,
                                                 const std::vector<SignatureElement>& ins,
                                                 const std::vector<SignatureElement>& outs,
                                                 const std::vector<std::uint32_t>& isa_words) {
    auto write_sig = [](const char* fourcc, const std::vector<SignatureElement>& elems) {
        std::vector<std::uint8_t> ch;
        const auto append_u32 = [&](std::uint32_t v) {
            const std::size_t p = ch.size();
            ch.resize(p + 4u);
            std::memcpy(ch.data() + p, &v, 4u);
        };
        std::vector<std::uint8_t> body;
        const auto b_u32 = [&](std::uint32_t v) {
            const std::size_t p = body.size();
            body.resize(p + 4u);
            std::memcpy(body.data() + p, &v, 4u);
        };
        b_u32(static_cast<std::uint32_t>(elems.size()));
        b_u32(8u);
        std::size_t str_base = 8u + elems.size() * 32u;
        std::vector<std::uint32_t> name_offs(elems.size());
        std::vector<std::uint8_t> strtab;
        for (std::size_t i = 0; i < elems.size(); ++i) {
            name_offs[i] = static_cast<std::uint32_t>(str_base + strtab.size());
            const auto& nm = elems[i].semantic_name;
            strtab.insert(strtab.end(), nm.begin(), nm.end());
            strtab.push_back(0u);
        }
        for (std::size_t i = 0; i < elems.size(); ++i) {
            b_u32(elems[i].stream);
            b_u32(name_offs[i]);
            b_u32(elems[i].semantic_index);
            b_u32(elems[i].system_value);
            b_u32(elems[i].component_type);
            b_u32(elems[i].register_index);
            b_u32(static_cast<std::uint32_t>(elems[i].mask) | (static_cast<std::uint32_t>(elems[i].rw_mask) << 8));
            b_u32(0u);
        }
        body.insert(body.end(), strtab.begin(), strtab.end());
        ch.insert(ch.end(), fourcc, fourcc + 4);
        append_u32(static_cast<std::uint32_t>(body.size()));
        ch.insert(ch.end(), body.begin(), body.end());
        return ch;
    };

    // PSV0 Chunk
    std::vector<std::uint8_t> psv_ch;
    {
        std::vector<std::uint8_t> psv(4u + 0x34u + 4u, 0u);
        const std::uint32_t info_sz = 0x34u;
        std::memcpy(psv.data(), &info_sz, 4u);
        psv[4u + 24u] = static_cast<std::uint8_t>(stage);
        psv_ch.insert(psv_ch.end(), {'P', 'S', 'V', '0'});
        const std::uint32_t sz = static_cast<std::uint32_t>(psv.size());
        psv_ch.resize(8u);
        std::memcpy(psv_ch.data() + 4u, &sz, 4u);
        psv_ch.insert(psv_ch.end(), psv.begin(), psv.end());
    }

    // ACCC Chunk mit FSPX + Sektion 6 (Praeambel + ISA)
    std::vector<std::uint8_t> accc_ch;
    {
        std::vector<std::uint32_t> payload_words = {
            0xD5800000u, 0x03FF0001u, 0x00000000u,
            0xD5800001u, 0x03FE0002u, 0x00000000u
        };
        payload_words.insert(payload_words.end(), isa_words.begin(), isa_words.end());
        const std::uint32_t sec_off = 32u;
        const std::uint32_t sec_sz = static_cast<std::uint32_t>(payload_words.size() * 4u);
        const std::uint32_t total_sz = sec_off + sec_sz;
        std::vector<std::uint8_t> fspx(total_sz, 0u);
        std::memcpy(fspx.data(), "FSPX", 4u);
        const std::uint32_t ver = 1u;
        const std::uint32_t cnt = 1u;
        const std::uint32_t sec_type = 6u;
        std::memcpy(fspx.data() + 4u, &ver, 4u);
        std::memcpy(fspx.data() + 8u, &cnt, 4u);
        std::memcpy(fspx.data() + 12u, &total_sz, 4u);
        std::memcpy(fspx.data() + 16u, &sec_type, 4u);
        std::memcpy(fspx.data() + 20u, &sec_off, 4u);
        std::memcpy(fspx.data() + 24u, &sec_sz, 4u);
        std::memcpy(fspx.data() + sec_off, payload_words.data(), sec_sz);

        accc_ch.insert(accc_ch.end(), {'A', 'C', 'C', 'C'});
        accc_ch.resize(8u);
        std::memcpy(accc_ch.data() + 4u, &total_sz, 4u);
        accc_ch.insert(accc_ch.end(), fspx.begin(), fspx.end());
    }

    auto isg = write_sig("ISG1", ins);
    auto osg = write_sig("OSG1", outs);
    const std::uint32_t header_sz = 32u + 4u * 4u;
    std::vector<std::uint8_t> dxbc(header_sz, 0u);
    std::memcpy(dxbc.data(), "DXBC", 4u);
    const std::uint32_t one = 1u;
    const std::uint32_t four = 4u;
    std::memcpy(dxbc.data() + 20u, &one, 4u);
    std::memcpy(dxbc.data() + 28u, &four, 4u);

    auto append_chunk = [&](std::size_t idx, const std::vector<std::uint8_t>& ch) {
        const std::uint32_t off = static_cast<std::uint32_t>(dxbc.size());
        std::memcpy(dxbc.data() + 32u + idx * 4u, &off, 4u);
        dxbc.insert(dxbc.end(), ch.begin(), ch.end());
    };
    append_chunk(0u, isg);
    append_chunk(1u, osg);
    append_chunk(2u, psv_ch);
    append_chunk(3u, accc_ch);
    const std::uint32_t tot = static_cast<std::uint32_t>(dxbc.size());
    std::memcpy(dxbc.data() + 24u, &tot, 4u);
    return dxbc;
}

bool TestNativeComputeCache(const std::filesystem::path& bin_dir) {
    const std::string declarations = "RWByteAddressBuffer output : register(u0);\n";
    const std::string code = "[numthreads(2,1,1)] void main(uint3 id : SV_DispatchThreadID) { output.Store(id.x*4, id.x+7); }";
    auto source = CompileHlslToSignedDxil(declarations + code, "main", ShaderStage::Compute);
    auto root = CompileHlslToSignedDxil(declarations + "[RootSignature(\"UAV(u0)\")]\n" + code, "main", ShaderStage::Compute);
    if (!source.success || !root.success) return false;
    ShaderDiskCache cache;
    const auto dir = bin_dir / ("native_compute_cache_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    cache.SetDirectory(dir);
    if (OptimizeNativeCompute(cache, root.bytecode) || cache.GetStats().misses) return false;
    const auto reference = OptimizeNativeCompute(cache, source.bytecode);
    std::error_code ec;
    const std::filesystem::directory_iterator entry(dir, ec);
    if (!reference || ec || entry == std::filesystem::directory_iterator{}) return false;
    const auto path = entry->path();
    const auto key = path.stem().string();
    cache.ClearMemoryCache();
    const auto warm = OptimizeNativeCompute(cache, source.bytecode);
    bool ok = warm && warm->bytes == reference->bytes && cache.GetStats().disk_hits == 1 && cache.GetStats().writes == 1;
    std::vector<std::uint8_t> payload;
    if (ok) ok = cache.Lookup(key, payload) && payload.size() > reference->bytes.size();
    // Recompute the outer cache checksum on purpose. Validate the inner DXIL
    // signature and source identity even when the on-disk envelope is intact.
    for (const auto offset : {size_t{4}, payload.empty() ? size_t{0} : payload.size() - 1}) {
        if (!ok) break;
        payload[offset] ^= 0x21;
        const auto before = cache.GetStats().writes;
        ok = cache.Store(key, payload);
        cache.ClearMemoryCache();
        const auto repaired = OptimizeNativeCompute(cache, source.bytecode);
        ok &= repaired && repaired->bytes == reference->bytes && cache.GetStats().writes == before + 2;
        payload[offset] ^= 0x21;
    }
    std::filesystem::remove(path, ec);
    std::filesystem::remove(dir, ec);
    std::printf("[%s] Native compute cache, source identity, Microsoft signature and embedded-root preservation\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool TestPreparedPixelCache(const std::filesystem::path& bin_dir) {
    const auto source = CompileHlslToSignedDxil(
        "float4 main(float4 pos : SV_Position) : SV_Target { return pos * 0.5; }", "main", ShaderStage::Pixel);
    const auto other = CompileHlslToSignedDxil(
        "float4 main(float4 pos : SV_Position) : SV_Target { return pos + 0.5; }", "main", ShaderStage::Pixel);
    if (!source.success || !other.success) return false;
    ShaderDiskCache cache;
    const auto dir = bin_dir / ("native_pixel_cache_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(GetTickCount64()));
    cache.SetDirectory(dir);
    bool ok = !PreparedNativePixel(cache, source.bytecode) && cache.GetStats().writes == 0;
    const auto prepared = PreparedNativePixel(cache, source.bytecode, true);
    cache.ClearMemoryCache();
    const auto loaded = PreparedNativePixel(cache, source.bytecode);
    ok &= prepared && loaded && prepared->bytes == loaded->bytes && cache.GetStats().disk_hits == 1;
    ok &= !PreparedNativePixel(cache, other.bytecode) && !OptimizeNativeCompute(cache, source.bytecode) && cache.GetStats().writes == 1;
    std::error_code ec;
    const std::filesystem::directory_iterator entry(dir, ec);
    if (ec || entry == std::filesystem::directory_iterator{}) return false;
    const auto path = entry->path();
    const auto key = path.stem().string();
    std::vector<std::uint8_t> payload;
    if (cache.Lookup(key, payload) && payload.size() > 32) {
        // The outer file checksum is valid. The native signature or provenance
        // is not. A runtime lookup must never rebuild or use either candidate.
        for (const auto offset : {size_t{4}, payload.size() - 1}) {
            payload[offset] ^= 1;
            ok &= cache.Store(key, payload);
            cache.ClearMemoryCache();
            const auto writes = cache.GetStats().writes;
            ok &= !PreparedNativePixel(cache, source.bytecode) && cache.GetStats().writes == writes;
            payload[offset] ^= 1;
        }
    } else ok = false;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(dir, ec);
    std::printf("[%s] Offline pixel variants, independent persistent lookup and safe runtime fallback\n", ok ? "PASS" : "FAIL");
    return ok;
}

bool TestRealGta6ContainersAndCache(const std::filesystem::path& bin_dir) {
    const auto cache_dir = bin_dir / (L"test_shader_cache_" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(cache_dir, ec);

    // 1. Authentische Scarlett Shader-Container aus GTA6 Read-Only pruefen (falls vorhanden)
    const std::filesystem::path exe_path = LR"(i:\1-gta6xbox\GTA6\game_scarlett_master.exe)";
    if (std::filesystem::exists(exe_path, ec)) {
        std::ifstream f(exe_path, std::ios::binary);
        f.seekg(0x688cd3c);
        std::vector<std::uint8_t> blob(992u);
        f.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()));

        ShaderRecompiler rec;
        rec.Initialize(cache_dir, 6u);
        const auto r1 = rec.Recompile(blob.data(), blob.size(), ShaderStage::Vertex);
        if (!r1.success || r1.source_kind != ContainerKind::ScarlettXdatFssm ||
            r1.decoded_inst_count < 10u || r1.dxil_bytecode.size() < 64u) {
            std::fprintf(stderr, "[FAIL] Recompile game_scarlett_master.exe XDAT shader failed: %s\n", r1.diagnostic.c_str());
            return false;
        }
        std::printf("[PASS] GTA6 EXE XDAT->XBCH->FSSM shader recompiled (%u RDNA2 insts -> %zu B signed DXIL)\n",
                    r1.decoded_inst_count, r1.dxil_bytecode.size());

        // Warm-Disk-Hit ueber neue Instanz
        ShaderRecompiler rec2;
        rec2.Initialize(cache_dir, 6u);
        const auto r2 = rec2.Recompile(blob.data(), blob.size(), ShaderStage::Vertex);
        if (!r2.success || !r2.from_cache || rec2.Cache().GetStats().disk_hits != 1u ||
            r2.dxil_bytecode != r1.dxil_bytecode) {
            std::fprintf(stderr, "[FAIL] Disk shader cache warm hit check failed\n");
            return false;
        }
        std::printf("[PASS] Shader disk cache hit verified (disk_hits=1, dxc_compiles=0)\n");

        // Korruptions-Recovery pruefen
        const auto cache_file = cache_dir / (r1.cache_key_hex + ".dxilc");
        {
            std::ofstream cf(cache_file, std::ios::binary | std::ios::trunc);
            const char junk[] = "CORRUPTED_DXIL";
            cf.write(junk, sizeof(junk));
        }
        ShaderRecompiler rec3;
        rec3.Initialize(cache_dir, 6u);
        const auto r3 = rec3.Recompile(blob.data(), blob.size(), ShaderStage::Vertex);
        if (!r3.success || r3.from_cache || rec3.Cache().GetStats().corrupt_evictions != 1u) {
            std::fprintf(stderr, "[FAIL] Corrupt cache self-healing failed\n");
            return false;
        }
        std::printf("[PASS] Corrupt cache file evicted & recompiled cleanly\n");
    }

    const std::filesystem::path ffx_path = LR"(i:\1-gta6xbox\GTA6\amd_fidelityfx_upscaler_xbox.dll)";
    if (std::filesystem::exists(ffx_path, ec)) {
        std::ifstream f(ffx_path, std::ios::binary);
        f.seekg(0x6f1b0);
        std::vector<std::uint8_t> blob(4376u);
        f.read(reinterpret_cast<char*>(blob.data()), static_cast<std::streamsize>(blob.size()));

        ShaderRecompiler rec;
        rec.Initialize(cache_dir, 6u);
        const auto r = rec.Recompile(blob.data(), blob.size(), ShaderStage::Compute);
        if (!r.success || r.source_kind != ContainerKind::ScarlettAcccFspx || r.decoded_inst_count < 20u) {
            std::fprintf(stderr, "[FAIL] Recompile FFX ACCC/FSPX shader failed: %s\n", r.diagnostic.c_str());
            return false;
        }
        std::printf("[PASS] FFX ACCC->FSPX Compute shader recompiled (%u RDNA2 insts -> %zu B signed DXIL)\n",
                    r.decoded_inst_count, r.dxil_bytecode.size());
    }

    std::filesystem::remove_all(cache_dir, ec);
    return true;
}

bool TestGpuComputeAndGraphicsPsos() {
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev_raw)) || !dev_raw) {
        std::fprintf(stderr, "[FAIL] D3D12XboxCreateDevice failed\n");
        return false;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    VtblCall<QiFn>(dev_raw, 0x00)(dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag ? diag->GetNativeDevice() : nullptr;

    // ------------------------------------------------------------------------
    // 1. Echter RDNA-2 Compute-Shader mit Branch + Loop + buffer_store_dword
    //    Input v0 = ThreadID (0..3).
    //    Rechnet: s0 = 3; loop: v2 = v2 + 10; s0 -= 1; cmp gt s0, 0; cbranch loop
    //    v3 = v0 << 2 (Byte-Offset fuer g_uav0.Store), v4 = v0 + 100 + v2 (= v0 + 130)
    // ------------------------------------------------------------------------
    const std::vector<std::uint32_t> cs_isa = {
        EncSopk(0u, 0u, 3),            // 0: s_movk_i32 s0, 3
        EncVop1(1u, 2u, 128u),         // 1: v_mov_b32 v2, 0
        EncVop2(37u, 2u, 2u, 138u),    // 2: v_add_nc_u32 v2, 10, v2 (loop start PC=2)
        EncSopk(15u, 0u, -1),          // 3: s_addk_i32 s0, -1
        EncSopc(2u, 128u, 0u),         // 4: s_cmp_gt_i32 s0, 0
        EncSopp(5u, -4),               // 5: s_cbranch_scc1 -4 (ziel = 5 + 1 - 4 = 2)
        EncVop2(26u, 3u, 0u, 130u),    // 6: v_lshlrev_b32 v3, 2, v0 (v3 = v0 * 4)
        EncVop2(37u, 4u, 0u, 256u + 2u), // 7: v_add_nc_u32 v4, v2, v0 (v4 = 30 + dtid.x)
        EncVop2(37u, 4u, 4u, 255u),    // 8-9: v_add_nc_u32 v4, 0x64(100), v4 (v4 = 130 + dtid.x)
        100u,                          // Literal 100
        EncMubuf0(28u, true, 0u),      // 10-11: buffer_store_dword v4, v3, ... (offen=1)
        EncMubuf1(3u, 4u, 0u),
        EncSopp(1u, 0)                 // 12: s_endpgm
    };

    D3D12_COMPUTE_PIPELINE_STATE_DESC cdesc{};
    cdesc.CS.pShaderBytecode = cs_isa.data();
    cdesc.CS.BytecodeLength = cs_isa.size() * sizeof(std::uint32_t);
    void* c_pso = nullptr;
    using CreateComputePsoFn = HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
    const HRESULT hr_c = VtblCall<CreateComputePsoFn>(dev_raw, 0x58)(dev_raw, &cdesc, xsx::d3d::kIidID3D12PipelineState, &c_pso);

    // CommandQueue (+0x40), Allocator (+0x48), CommandList (+0x60)
    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    void* q_raw = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    void* cl_raw = nullptr;
    using CreateQFn = HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**);
    using CreateAllocFn = HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**);
    using CreateClFn = HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**);
    VtblCall<CreateQFn>(dev_raw, 0x40)(dev_raw, &qd, xsx::d3d::kIidID3D12CommandQueue, &q_raw);
    VtblCall<CreateAllocFn>(dev_raw, 0x48)(dev_raw, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    VtblCall<CreateClFn>(dev_raw, 0x60)(dev_raw, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, c_pso, xsx::d3d::kIidID3D12GraphicsCommandList, &cl_raw);

    // UAV Buffer + Readback Buffer
    ID3D12Resource* uav_buf = nullptr;
    ID3D12Resource* rb_buf = nullptr;
    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC bdesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC rdesc = bdesc;
    rdesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    // The UAV is bound through the title command list: a title buffer and its title address (PKT-27, RA P1-02).
    auto uav_title = xsx::test::CreateTitleBuffer(dev_raw, diag, D3D12_HEAP_TYPE_DEFAULT, bdesc.Width, bdesc.Flags,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    uav_buf = uav_title.native;
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rdesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb_buf));

    // Root Signature fuer u0 erstellen & ausfuehren
    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp.Descriptor = {0, 0};
    D3D12_ROOT_SIGNATURE_DESC rs_d{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto p_ser = reinterpret_cast<PfnSer>(reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
    ID3DBlob* rs_blob = nullptr;
    p_ser(&rs_d, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr);
    ID3D12RootSignature* rs = nullptr;
    nat_dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs));
    rs_blob->Release();

    // Unwrap CommandList + CommandQueue fuer direkten Dispatch-Test mit native uav_buf
    using SetCRsFn = void(WINAPI*)(void*, ID3D12RootSignature*);
    using SetCUavFn = void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS);
    using DispatchFn = void(WINAPI*)(void*, UINT, UINT, UINT);
    using CopyBufFn = void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64);
    using BarrierFn = void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*);
    using CloseFn = HRESULT(WINAPI*)(void*);
    using ExecFn = void(WINAPI*)(void*, UINT, void* const*);

    VtblCall<SetCRsFn>(cl_raw, 0x108)(cl_raw, rs);
    VtblCall<SetCUavFn>(cl_raw, 0x168)(cl_raw, 0u, uav_title.va);
    VtblCall<DispatchFn>(cl_raw, 0x70)(cl_raw, 4u, 1u, 1u);

    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition = {uav_buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1u, &bar);
    VtblCall<CopyBufFn>(cl_raw, 0x78)(cl_raw, rb_buf, 0ULL, uav_buf, 0ULL, 16ULL);
    VtblCall<CloseFn>(cl_raw, 0x48)(cl_raw);
    void* lists[1] = {cl_raw};
    VtblCall<ExecFn>(q_raw, 0x50)(q_raw, 1u, lists);

    // Warten ueber native Queue aus XboxDevice Telemetry? WrapQueue->native nutzen wir via WaitQueueGpu nicht noetig, Signal auf q_raw (+0x70)
    ID3D12Fence* cs_fence = nullptr;
    nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cs_fence));
    using SigFn = HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64);
    VtblCall<SigFn>(q_raw, 0x80)(q_raw, cs_fence, 1ULL);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (cs_fence->GetCompletedValue() < 1ULL) {
        cs_fence->SetEventOnCompletion(1ULL, ev);
        WaitForSingleObject(ev, 5000);
    }
    if (ev) CloseHandle(ev);
    cs_fence->Release();

    void* mapped = nullptr;
    rb_buf->Map(0, nullptr, &mapped);
    std::uint32_t out_vals[4]{};
    if (mapped) std::memcpy(out_vals, mapped, sizeof(out_vals));
    rb_buf->Unmap(0, nullptr);

    if (FAILED(hr_c) || !c_pso || out_vals[0] != 130u || out_vals[1] != 131u || out_vals[2] != 132u || out_vals[3] != 133u) {
        std::fprintf(stderr, "[FAIL] GPU RDNA2 Compute execution mismatch: got [%u, %u, %u, %u]\n",
                     out_vals[0], out_vals[1], out_vals[2], out_vals[3]);
        return false;
    }
    std::printf("[PASS] RDNA2 Compute Shader (loop + branch + buffer_store_dword) executed on GPU: [%u, %u, %u, %u]\n",
                out_vals[0], out_vals[1], out_vals[2], out_vals[3]);

    // ------------------------------------------------------------------------
    // 2. Graphics PSO Stream (+0x2B0 Dev2_CreatePipelineState) mit ACCC/FSPX VS + PS
    //    VS: Fullscreen Triangle per SV_VertexID (v0 = vid):
    //        vid==0 -> (-1, -1), vid==1 -> (3, -1), vid==2 -> (-1, 3), z=0, w=1
    //        Vereinfacht: Test-VS setzt pos0 = float4(v4, v5, 0, 1) mit v4=(vid==1)?3:-1, v5=(vid==2)?3:-1
    //    PS: setzt mrt0 = float4(0.25, 0.50, 0.75, 1.0) -> RGBA(64, 128, 191, 255)
    // ------------------------------------------------------------------------
    const auto float_bits = [](float f) {
        std::uint32_t u = 0;
        std::memcpy(&u, &f, 4);
        return u;
    };
    // VS: prueft v0 == 1 -> pos = (3,-1,0,1), v0 == 2 -> pos = (-1,3,0,1), sonst (-1,-1,0,1)
    // Der Einfachheit halber in VOP1/SOP: v4 = -1.0f, v5 = -1.0f, v6 = 0.0f, v7 = 1.0f; wenn dt/vid==1 -> v4=3.0f ...
    // Oder mit VCC: v_cmp_eq_u32 (kombiniert ueber s_mov + branch): nutzen wir sauber RDNA2 Branch!
    // Block 0: v4=-1, v5=-1, v6=0, v7=1; v_mov v10=v0; v_add_nc s0... einfacher: s_movk / oder einfach VOP1:
    // Da VOP1/VOP2 direkt arbeiten: machen wir vs_isa ueber v0 direkt:
    //   v1 = float(v0): v_cvt_f32_u32 v1, v0
    //   v2 = v1 * 4.0f (136? InlineFloatBits 246 = 4.0f):
    //   vid=0: x=0-1=-1, vid=1: x=4-1=3! Also v4 = v1 * 4.0f + (-1.0f) -> Fuer vid=2 waere x=7 (deckt Viewport ebenfalls voll ab!)
    //   Wait: vid=0 -> (-1,-1), vid=1 -> (3,-1), vid=2 -> (-1,3):
    //   x: vid==1 => 3, vid!=1 => -1; y: vid==2 => 3, vid!=2 => -1.
    //   Aber noch viel robuster fuer Fullscreen:
    //   vid=0: x=-1, y=-1; vid=1: x=3, y=-1; vid=2: x=-1, y=7 -> Spannt Riesendreieck auf!
    //   y = (vid & 2) * 2.0f - 1.0f! Und x = (vid & 1) * 4.0f - 1.0f!
    //   Das braucht ZERO Branches!
    //   v1 = v0 & 1; v2 = float(v1); v4 = v2 * 4.0f - 1.0f
    //   v3 = v0 & 2; v8 = float(v3); v5 = v8 * 2.0f - 1.0f
    //   v6 = 0.0f; v7 = 1.0f; exp pos0 (12), v4,v5,v6,v7, done=1
    const std::vector<std::uint32_t> vs_isa = {
        EncVop2(27u, 1u, 0u, 129u),        // v_and_b32 v1, 1, v0
        EncVop1(6u, 2u, 256u + 1u),        // v_cvt_f32_u32 v2, v1 (gfx10 op=6)
        EncVop2(8u, 2u, 2u, 246u),         // v_mul_f32 v2, 4.0f, v2 (gfx10 op=8)
        EncVop2(3u, 4u, 2u, 243u),         // v_add_f32 v4, -1.0f, v2
        EncVop2(27u, 3u, 0u, 130u),        // v_and_b32 v3, 2, v0
        EncVop1(6u, 8u, 256u + 3u),        // v_cvt_f32_u32 v8, v3 (gfx10 op=6)
        EncVop2(8u, 8u, 8u, 244u),         // v_mul_f32 v8, 2.0f, v8 (gfx10 op=8)
        EncVop2(4u, 5u, 8u, 242u),         // v_sub_f32 v5, 1.0f, v8 -> Clockwise (-1,1),(3,1),(-1,-3)
        EncVop1(1u, 6u, 128u),             // v_mov_b32 v6, 0
        EncVop1(1u, 7u, 242u),             // v_mov_b32 v7, 1.0f
        EncExp0(12u, 0xFu, false, true),   // exp pos0, v4, v5, v6, v7, done (gfx10 0x3E)
        EncExp1(4u, 5u, 6u, 7u),
        EncSopp(1u, 0)                     // s_endpgm
    };
    const std::vector<std::uint32_t> ps_isa = {
        EncVop1(1u, 0u, 255u), float_bits(0.25f), // v0 = 0.25f
        EncVop1(1u, 1u, 240u),                    // v1 = 0.50f
        EncVop1(1u, 2u, 255u), float_bits(0.75f), // v2 = 0.75f
        EncVop1(1u, 3u, 242u),                    // v3 = 1.00f
        EncExp0(0u, 0xFu, false, true),           // exp mrt0, v0, v1, v2, v3, done
        EncExp1(0u, 1u, 2u, 3u),
        EncSopp(1u, 0)                            // s_endpgm
    };

    SignatureElement vs_in{"SV_VertexID", 0, 6, 1, 0, 1, 1, 0};
    SignatureElement vs_out{"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 0};
    SignatureElement ps_in{"SV_Position", 0, 1, 3, 0, 0xF, 0xF, 0};
    SignatureElement ps_out{"SV_Target", 0, 64, 3, 0, 0xF, 0xF, 0};

    const auto vs_dxbc = BuildSyntheticAcccDxbc(ShaderStage::Vertex, {vs_in}, {vs_out}, vs_isa);
    const auto ps_dxbc = BuildSyntheticAcccDxbc(ShaderStage::Pixel, {ps_in}, {ps_out}, ps_isa);

    // Authentischer D3D12 Pipeline State Stream wie in game_scarlett_master.exe @ 0x14086F090
    struct GfxStream {
        StreamSubobject<ID3D12RootSignature*, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE> rs;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
        StreamSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtvs;
    } stream{};
    stream.rs.inner = rs;
    stream.vs.inner = {vs_dxbc.data(), vs_dxbc.size()};
    stream.ps.inner = {ps_dxbc.data(), ps_dxbc.size()};
    stream.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    stream.rtvs.inner.NumRenderTargets = 1;
    stream.rtvs.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;

    D3D12_PIPELINE_STATE_STREAM_DESC stream_desc{sizeof(stream), &stream};
    void* gfx_pso = nullptr;
    using CreateStreamPsoFn = HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**);
    const HRESULT hr_g = VtblCall<CreateStreamPsoFn>(dev_raw, 0x2B0)(
        dev_raw, &stream_desc, xsx::d3d::kIidID3D12PipelineState, &gfx_pso);

    // RenderTarget (64x64 RGBA8) + RTV Heap ueber XboxDevice (+0xD8, +0x70, +0xA0) + DrawInstanced(3,1,0,0)
    void* rt = nullptr;
    ID3D12Resource* rt_rb = nullptr;
    D3D12_RESOURCE_DESC rt_desc{};
    rt_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rt_desc.Width = 64;
    rt_desc.Height = 64;
    rt_desc.DepthOrArraySize = 1;
    rt_desc.MipLevels = 1;
    rt_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rt_desc.SampleDesc = {1, 0};
    rt_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    using CreateCommFn = HRESULT(WINAPI*)(void*, const D3D12_HEAP_PROPERTIES*, D3D12_HEAP_FLAGS, const D3D12_RESOURCE_DESC*, D3D12_RESOURCE_STATES, const D3D12_CLEAR_VALUE*, REFIID, void**);
    using CreateHeapFn = HRESULT(WINAPI*)(void*, const D3D12_DESCRIPTOR_HEAP_DESC*, REFIID, void**);
    using GetCpuStartFn = std::uint64_t(WINAPI*)(void*);
    using CreateRtvFn = void(WINAPI*)(void*, void*, const D3D12_RENDER_TARGET_VIEW_DESC*, std::uint64_t);
    VtblCall<CreateCommFn>(dev_raw, 0xD8)(dev_raw, &hp_def, D3D12_HEAP_FLAG_NONE, &rt_desc, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, xsx::d3d::kIidID3D12Resource, &rt);

    D3D12_RESOURCE_DESC rt_rb_desc = rdesc;
    rt_rb_desc.Width = 64ULL * 256ULL;
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rt_rb_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rt_rb));

    D3D12_DESCRIPTOR_HEAP_DESC rtv_hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    void* rtv_heap = nullptr;
    VtblCall<CreateHeapFn>(dev_raw, 0x70)(dev_raw, &rtv_hd, xsx::d3d::kIidID3D12DescriptorHeap, &rtv_heap);
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv_h{static_cast<SIZE_T>(VtblCall<GetCpuStartFn>(rtv_heap, 0x48)(rtv_heap))};
    VtblCall<CreateRtvFn>(dev_raw, 0xA0)(dev_raw, rt, nullptr, static_cast<std::uint64_t>(rtv_h.ptr));

    alloc->Reset();
    using ResetFn = HRESULT(WINAPI*)(void*, ID3D12CommandAllocator*, void*);
    using SetGRsFn = void(WINAPI*)(void*, ID3D12RootSignature*);
    using SetTopoFn = void(WINAPI*)(void*, D3D12_PRIMITIVE_TOPOLOGY);
    using SetVpFn = void(WINAPI*)(void*, UINT, const D3D12_VIEWPORT*);
    using SetScFn = void(WINAPI*)(void*, UINT, const D3D12_RECT*);
    using SetRtFn = void(WINAPI*)(void*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, BOOL, const D3D12_CPU_DESCRIPTOR_HANDLE*);
    using DrawFn = void(WINAPI*)(void*, UINT, UINT, UINT, UINT);
    using CopyTexFn = void(WINAPI*)(void*, const D3D12_TEXTURE_COPY_LOCATION*, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION*, const D3D12_BOX*);

    VtblCall<ResetFn>(cl_raw, 0x50)(cl_raw, alloc, gfx_pso);
    VtblCall<SetGRsFn>(cl_raw, 0x110)(cl_raw, rs);
    VtblCall<SetTopoFn>(cl_raw, 0xA0)(cl_raw, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    D3D12_VIEWPORT vp{0.0f, 0.0f, 64.0f, 64.0f, 0.0f, 1.0f};
    D3D12_RECT sc{0, 0, 64, 64};
    VtblCall<SetVpFn>(cl_raw, 0xA8)(cl_raw, 1u, &vp);
    VtblCall<SetScFn>(cl_raw, 0xB0)(cl_raw, 1u, &sc);
    VtblCall<SetRtFn>(cl_raw, 0x190)(cl_raw, 1u, &rtv_h, TRUE, nullptr);
    VtblCall<DrawFn>(cl_raw, 0x60)(cl_raw, 3u, 1u, 0u, 0u);

    bar.Transition = {static_cast<ID3D12Resource*>(rt), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
    VtblCall<BarrierFn>(cl_raw, 0xD0)(cl_raw, 1u, &bar);

    D3D12_TEXTURE_COPY_LOCATION dst_loc{rt_rb, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst_loc.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 64, 1, 256};
    D3D12_TEXTURE_COPY_LOCATION src_loc{static_cast<ID3D12Resource*>(rt), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    VtblCall<CopyTexFn>(cl_raw, 0x80)(cl_raw, &dst_loc, 0u, 0u, 0u, &src_loc, nullptr);
    VtblCall<CloseFn>(cl_raw, 0x48)(cl_raw);
    VtblCall<ExecFn>(q_raw, 0x50)(q_raw, 1u, lists);

    nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cs_fence));
    VtblCall<SigFn>(q_raw, 0x80)(q_raw, cs_fence, 1ULL);
    ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (cs_fence->GetCompletedValue() < 1ULL) {
        cs_fence->SetEventOnCompletion(1ULL, ev);
        WaitForSingleObject(ev, 5000);
    }
    if (ev) CloseHandle(ev);
    cs_fence->Release();

    void* rt_mapped = nullptr;
    rt_rb->Map(0, nullptr, &rt_mapped);
    std::uint8_t px[4]{};
    if (rt_mapped) std::memcpy(px, static_cast<const std::uint8_t*>(rt_mapped) + 256u * 32u + 32u * 4u, 4u);
    rt_rb->Unmap(0, nullptr);

    xsx::d3d::XsxD3D12Telemetry tel{};
    if (diag) diag->GetTelemetry(&tel);

    using RelFn = ULONG(WINAPI*)(void*);
    if (gfx_pso) VtblCall<RelFn>(gfx_pso, 0x10)(gfx_pso);
    if (c_pso) VtblCall<RelFn>(c_pso, 0x10)(c_pso);
    VtblCall<RelFn>(cl_raw, 0x10)(cl_raw);
    VtblCall<RelFn>(q_raw, 0x10)(q_raw);
    if (rtv_heap) VtblCall<RelFn>(rtv_heap, 0x10)(rtv_heap);
    rt_rb->Release();
    if (rt) VtblCall<RelFn>(rt, 0x10)(rt);
    rs->Release();
    rb_buf->Release();
    xsx::test::ReleaseTitleBuffer(uav_title);
    alloc->Release();
    if (diag) diag->Release();
    VtblCall<RelFn>(dev_raw, 0x10)(dev_raw);

    if (FAILED(hr_g) || !gfx_pso || px[0] < 60 || px[0] > 68 || px[1] < 124 || px[1] > 132 || px[2] < 188 || px[2] > 195 || px[3] != 255) {
        std::fprintf(stderr, "[FAIL] GPU RDNA2 Graphics PSO stream pixel mismatch: RGBA(%u,%u,%u,%u)\n",
                     px[0], px[1], px[2], px[3]);
        return false;
    }
    if (tel.native_pso_count < 2ULL || (tel.shaders_recompiled + tel.shader_cache_hits) < 3ULL) {
        std::fprintf(stderr, "[FAIL] Unexpected D3D12 shader telemetry: pso=%llu, recompiled=%llu, cache_hits=%llu\n",
                     tel.native_pso_count, tel.shaders_recompiled, tel.shader_cache_hits);
        return false;
    }

    std::printf("[PASS] RDNA2 Graphics PSO (+0x2B0 stream) rendered RGBA(%u,%u,%u,%u) (native_psos=%llu, recompiled=%llu, cache_hits=%llu)\n",
                px[0], px[1], px[2], px[3], tel.native_pso_count, tel.shaders_recompiled, tel.shader_cache_hits);
    return true;
}

bool TestPkt11Rdna2Extensions() {
    // 1. VOP3P (v_pk_fma_f16) + DS (ds_write_b32 + s_barrier + ds_read_b32) + VOPC + Wave64 (v_readfirstlane_b32)
    //    Prueft Dekodierung, HLSL-Emission, DXC-Kompilierung und echte GPU-Ausfuehrung!
    const auto enc_vopc = [](std::uint32_t op, std::uint32_t vs1, std::uint32_t s0) -> std::uint32_t {
        return (0x3Eu << 25) | ((op & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
    };
    const auto enc_vop3p0 = [](std::uint32_t op, std::uint8_t opsel_hi, std::uint8_t opsel, std::uint8_t vdst) -> std::uint32_t {
        return (0x198u << 23) | ((op & 0x7Fu) << 16) | (((opsel_hi >> 2) & 1u) << 14) |
               ((opsel & 0x7u) << 11) | vdst;
    };
    const auto enc_vop3p1 = [](std::uint8_t opsel_hi, std::uint32_t s0, std::uint32_t s1, std::uint32_t s2) -> std::uint32_t {
        return ((static_cast<std::uint32_t>(opsel_hi) & 0x3u) << 27) |
               ((s2 & 0x1FFu) << 18) | ((s1 & 0x1FFu) << 9) | (s0 & 0x1FFu);
    };
    const auto enc_ds0 = [](std::uint32_t op, std::uint16_t off) -> std::uint32_t {
        return (0x36u << 26) | ((op & 0xFFu) << 18) | off;
    };
    const auto enc_ds1 = [](std::uint8_t addr, std::uint8_t data0, std::uint8_t vdst) -> std::uint32_t {
        return (static_cast<std::uint32_t>(vdst) << 24) | (static_cast<std::uint32_t>(data0) << 8) | addr;
    };
    const auto enc_mimg0 = [](std::uint32_t op, std::uint8_t dmask) -> std::uint32_t {
        return (0x3Cu << 26) | ((op & 0x7Fu) << 18) | ((static_cast<std::uint32_t>(dmask) & 0xFu) << 8) | (1u << 3);
    };
    const auto enc_mimg1 = [](std::uint8_t vaddr, std::uint8_t vdata) -> std::uint32_t {
        return (static_cast<std::uint32_t>(vdata) << 8) | vaddr;
    };

    // v1 = packed fp16 (2.0, 3.0) = 0x42004000, v2 = packed fp16 (4.0, 5.0) = 0x45004400, v3 = (1.0, 2.0) = 0x40003C00
    // v4 = v_pk_fma_f16(v1, v2, v3) -> lo = 2*4+1 = 9.0 (0x4880), hi = 3*5+2 = 17.0 (0x4C40) => 0x4C404880
    // LDS round-trip: v5 = v0 * 4; ds_write_b32 [v5], v4; s_barrier; ds_read_b32 v6, [v5];
    // WaveReadLaneFirst(v6) -> s4; store v6 ^ (s4 & 0) -> v6 into g_uav0[v5]
    const std::vector<std::uint32_t> ext_cs_isa = {
        EncVop1(1u, 1u, 255u), 0x42004000u,                        // v1 = (2.0h, 3.0h)
        EncVop1(1u, 2u, 255u), 0x45004400u,                        // v2 = (4.0h, 5.0h)
        EncVop1(1u, 3u, 255u), 0x40003C00u,                        // v3 = (1.0h, 2.0h)
        enc_vop3p0(14u, 0x7u, 0x0u, 4u),                           // v_pk_fma_f16 v4, v1, v2, v3 (gfx10 op=14)
        enc_vop3p1(0x7u, 256u + 1u, 256u + 2u, 256u + 3u),
        EncVop2(26u, 5u, 0u, 130u),                                // v5 = v0 << 2
        enc_ds0(13u, 0u), enc_ds1(5u, 4u, 0u),                     // ds_write_b32 [v5], v4
        EncSopp(10u, 0),                                           // s_barrier
        enc_ds0(54u, 0u), enc_ds1(5u, 0u, 6u),                     // ds_read_b32 v6, [v5]
        EncVop1(2u, 4u, 256u + 6u),                                // v_readfirstlane_b32 s4, v6
        enc_vopc(0x82u, 0u, 128u),                                 // v_cmp_eq_i32 vcc, 0, v0
        EncMubuf0(28u, true, 0u), EncMubuf1(5u, 6u, 0u),           // buffer_store_dword v6, v5
        EncSopp(1u, 0)                                             // s_endpgm
    };

    // 2. MIMG image_get_resinfo + image_sample Shader-Kompilations-Check mit DefaultRootSignature
    const std::vector<std::uint32_t> mimg_cs_isa = {
        EncVop1(1u, 1u, 128u),                                     // v1 = 0.0f
        EncVop1(1u, 2u, 128u),                                     // v2 = 0.0f
        enc_mimg0(14u, 0x3u), enc_mimg1(1u, 3u),                   // image_get_resinfo v[3:4], v1, g_tex0 (gfx10 op=14)
        enc_mimg0(32u, 0xFu), enc_mimg1(1u, 5u),                   // image_sample v[5:8], v[1:2], g_tex0, g_samp0
        EncVop2(26u, 9u, 0u, 130u),                                // v9 = v0 << 2
        EncMubuf0(28u, true, 0u), EncMubuf1(9u, 3u, 0u),           // buffer_store_dword v3, v9
        EncSopp(1u, 0)
    };

    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS params{};
    params.version = 0x20004u;
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &params, xsx::d3d::kIidID3D12Device11, &dev_raw)) || !dev_raw) {
        return false;
    }

    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    using QiFn = HRESULT(WINAPI*)(void*, REFIID, void**);
    VtblCall<QiFn>(dev_raw, 0x00)(dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag ? diag->GetNativeDevice() : nullptr;

    using CreateComputePsoFn = HRESULT(WINAPI*)(void*, const D3D12_COMPUTE_PIPELINE_STATE_DESC*, REFIID, void**);
    D3D12_COMPUTE_PIPELINE_STATE_DESC cdesc1{};
    cdesc1.CS = {ext_cs_isa.data(), ext_cs_isa.size() * sizeof(std::uint32_t)};
    void* pso_ext = nullptr;
    const HRESULT hr1 = VtblCall<CreateComputePsoFn>(dev_raw, 0x58)(dev_raw, &cdesc1, xsx::d3d::kIidID3D12PipelineState, &pso_ext);

    D3D12_COMPUTE_PIPELINE_STATE_DESC cdesc2{};
    cdesc2.CS = {mimg_cs_isa.data(), mimg_cs_isa.size() * sizeof(std::uint32_t)};
    void* pso_mimg = nullptr;
    const HRESULT hr2 = VtblCall<CreateComputePsoFn>(dev_raw, 0x58)(dev_raw, &cdesc2, xsx::d3d::kIidID3D12PipelineState, &pso_mimg);

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0};
    void* q_raw = nullptr;
    ID3D12CommandAllocator* alloc = nullptr;
    void* cl_raw = nullptr;
    VtblCall<HRESULT(WINAPI*)(void*, const D3D12_COMMAND_QUEUE_DESC*, REFIID, void**)>(dev_raw, 0x40)(
        dev_raw, &qd, xsx::d3d::kIidID3D12CommandQueue, &q_raw);
    VtblCall<HRESULT(WINAPI*)(void*, D3D12_COMMAND_LIST_TYPE, REFIID, void**)>(dev_raw, 0x48)(
        dev_raw, D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(&alloc));
    VtblCall<HRESULT(WINAPI*)(void*, UINT, D3D12_COMMAND_LIST_TYPE, ID3D12CommandAllocator*, void*, REFIID, void**)>(dev_raw, 0x60)(
        dev_raw, 0u, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso_ext, xsx::d3d::kIidID3D12GraphicsCommandList, &cl_raw);

    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    D3D12_RESOURCE_DESC bdesc{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 512, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC rdesc = bdesc;
    rdesc.Flags = D3D12_RESOURCE_FLAG_NONE;
    ID3D12Resource* uav_buf = nullptr;
    ID3D12Resource* rb_buf = nullptr;
    // The UAV is bound through the title command list: a title buffer and its title address (PKT-27, RA P1-02).
    auto uav_title = xsx::test::CreateTitleBuffer(dev_raw, diag, D3D12_HEAP_TYPE_DEFAULT, bdesc.Width, bdesc.Flags,
                                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    uav_buf = uav_title.native;
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rdesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb_buf));

    D3D12_ROOT_PARAMETER rp{};
    rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    rp.Descriptor = {0, 0};
    D3D12_ROOT_SIGNATURE_DESC rs_d{1, &rp, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    using PfnSer = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*, D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
    auto p_ser = reinterpret_cast<PfnSer>(reinterpret_cast<FARPROC>(&xsx::test::SerializeRootSignatureAsTitle));
    ID3DBlob* rs_blob = nullptr;
    p_ser(&rs_d, D3D_ROOT_SIGNATURE_VERSION_1, &rs_blob, nullptr);
    ID3D12RootSignature* rs = nullptr;
    nat_dev->CreateRootSignature(0, rs_blob->GetBufferPointer(), rs_blob->GetBufferSize(), IID_PPV_ARGS(&rs));
    rs_blob->Release();

    VtblCall<void(WINAPI*)(void*, ID3D12RootSignature*)>(cl_raw, 0x108)(cl_raw, rs);
    VtblCall<void(WINAPI*)(void*, UINT, D3D12_GPU_VIRTUAL_ADDRESS)>(cl_raw, 0x168)(cl_raw, 0u, uav_title.va);
    VtblCall<void(WINAPI*)(void*, UINT, UINT, UINT)>(cl_raw, 0x70)(cl_raw, 1u, 1u, 1u);

    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition = {uav_buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    VtblCall<void(WINAPI*)(void*, UINT, const D3D12_RESOURCE_BARRIER*)>(cl_raw, 0xD0)(cl_raw, 1u, &bar);
    VtblCall<void(WINAPI*)(void*, void*, UINT64, void*, UINT64, UINT64)>(cl_raw, 0x78)(cl_raw, rb_buf, 0ULL, uav_buf, 0ULL, 256ULL);
    VtblCall<HRESULT(WINAPI*)(void*)>(cl_raw, 0x48)(cl_raw);

    void* lists[1] = {cl_raw};
    VtblCall<void(WINAPI*)(void*, UINT, void* const*)>(q_raw, 0x50)(q_raw, 1u, lists);

    ID3D12Fence* fence = nullptr;
    nat_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    VtblCall<HRESULT(WINAPI*)(void*, ID3D12Fence*, UINT64)>(q_raw, 0x70)(q_raw, fence, 1ULL);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (fence->GetCompletedValue() < 1ULL) {
        fence->SetEventOnCompletion(1ULL, ev);
        WaitForSingleObject(ev, 5000u);
    }
    if (ev) CloseHandle(ev);
    fence->Release();

    std::uint32_t out_vals[4]{};
    void* mapped = nullptr;
    if (SUCCEEDED(rb_buf->Map(0, nullptr, &mapped)) && mapped) {
        std::memcpy(out_vals, mapped, sizeof(out_vals));
        rb_buf->Unmap(0, nullptr);
    }

    xsx::d3d::XsxD3D12Telemetry tel{};
    if (diag) diag->GetTelemetry(&tel);

    using RelFn = ULONG(WINAPI*)(void*);
    if (pso_mimg) VtblCall<RelFn>(pso_mimg, 0x10)(pso_mimg);
    if (pso_ext) VtblCall<RelFn>(pso_ext, 0x10)(pso_ext);
    VtblCall<RelFn>(cl_raw, 0x10)(cl_raw);
    VtblCall<RelFn>(q_raw, 0x10)(q_raw);
    rs->Release();
    rb_buf->Release();
    xsx::test::ReleaseTitleBuffer(uav_title);
    alloc->Release();
    if (diag) diag->Release();
    VtblCall<RelFn>(dev_raw, 0x10)(dev_raw);

    if (FAILED(hr1) || FAILED(hr2) || tel.native_pso_count < 2ULL ||
        out_vals[0] != 0x4C404880u || out_vals[3] != 0x4C404880u) {
        std::fprintf(stderr, "[FAIL] PKT-11 RDNA2 VOP3P+LDS+Wave64+MIMG check failed: hr1=0x%08lX hr2=0x%08lX psos=%llu out=[0x%08X, 0x%08X]\n",
                     static_cast<unsigned long>(hr1), static_cast<unsigned long>(hr2),
                     tel.native_pso_count, out_vals[0], out_vals[3]);
        return false;
    }
    std::printf("[PASS] PKT-11 RDNA2 VOP3P (v_pk_fma_f16=0x%08X), DS LDS+s_barrier, Wave64 & MIMG PSO verified on GPU\n",
                out_vals[0]);
    return true;
}

bool TestPkt13CorpusAndXboxPsoSlots(const std::filesystem::path& bin_dir) {
    const auto temp_dir = bin_dir / ("pkt13_corpus_unit_tmp_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(temp_dir, ec);

    // 1. Harvester Deduplizierung & Persistenz
    SignatureElement pos_out{};
    pos_out.semantic_name = "SV_Position";
    pos_out.system_value = 1u;
    pos_out.component_type = 3u;
    pos_out.mask = 0xFu;

    SignatureElement col_out{};
    col_out.semantic_name = "SV_Target";
    col_out.component_type = 3u;
    col_out.mask = 0xFu;

    const auto vs_blob = BuildSyntheticAcccDxbc(
        ShaderStage::Vertex, {}, {pos_out},
        {EncVop1(0x01u, 0u, 242u), EncExp0(12u, 0xFu, false, true), EncExp1(0u, 0u, 0u, 0u), EncSopp(0x01u, 0)});
    const auto ps_blob = BuildSyntheticAcccDxbc(
        ShaderStage::Pixel, {}, {col_out},
        {EncVop1(0x01u, 0u, 242u), EncExp0(0u, 0xFu, false, true), EncExp1(0u, 0u, 0u, 0u), EncSopp(0x01u, 0)});

    {
        ShaderCorpusHarvester harv;
        harv.SetDirectory(temp_dir);
        const bool w1 = harv.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVS");
        const bool w2 = harv.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVSDup");
        const bool w3 = harv.RecordBlob(ps_blob.data(), ps_blob.size(), ShaderStage::Pixel, "UnitPS");
        const auto st = harv.GetStats();
        if (!w1 || !w2 || !w3 || st.total_seen != 3u || st.unique_harvested != 2u || st.newly_written != 2u ||
            !std::filesystem::exists(temp_dir / "manifest.tsv")) {
            std::fprintf(stderr, "[FAIL] PKT-13 ShaderCorpusHarvester dedup failed (seen=%llu uniq=%llu new=%llu)\n",
                         st.total_seen, st.unique_harvested, st.newly_written);
            std::filesystem::remove_all(temp_dir, ec);
            return false;
        }
    }
    {
        ShaderCorpusHarvester harv2;
        harv2.SetDirectory(temp_dir);
        const bool w4 = harv2.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVSReload");
        const bool w5 = harv2.RecordBlob(ps_blob.data(), ps_blob.size(), ShaderStage::Pixel, "UnitPSReload");
        const auto st2 = harv2.GetStats();
        if (!w4 || !w5 || st2.existing_on_disk != 2u || st2.newly_written != 0u) {
            std::fprintf(stderr, "[FAIL] PKT-13 ShaderCorpusHarvester reload dedup failed (exist=%llu new=%llu)\n",
                         st2.existing_on_disk, st2.newly_written);
            std::filesystem::remove_all(temp_dir, ec);
            return false;
        }
    }

    // 1b. Root layouts are recorded beside the blob and rebuilt with the runtime fingerprint.
    PipelineRootLayout layout_a;
    layout_a.Add({0u, ScarlettRootDescKind::RootConstants, 0u, 0u});
    layout_a.Add({2u, ScarlettRootDescKind::RootCbv, 1u, 3u});
    layout_a.SetUserData({4u, 1u, 2u}, true, false);
    PipelineRootLayout layout_b;
    layout_b.SetUserData({1u, 1u}, true, true);
    {
        const std::string line = FormatCorpusLayoutLine(layout_a);
        PipelineRootLayout parsed_layout;
        const bool ok = ParseCorpusLayoutLine(line, parsed_layout);
        std::string tampered = line;
        tampered.replace(tampered.find(" 4,1,2 "), 7u, " 4,1,3 ");
        PipelineRootLayout dummy;
        const bool tampered_ok = ParseCorpusLayoutLine(tampered, dummy);
        const bool short_ok = ParseCorpusLayoutLine(line.substr(0u, line.rfind(' ')), dummy);
        PipelineRootLayout parsed_b;
        const bool ok_b = ParseCorpusLayoutLine(FormatCorpusLayoutLine(layout_b), parsed_b);
        if (!ok || parsed_layout.fingerprint != layout_a.fingerprint || parsed_layout.direct.size() != 2u ||
            parsed_layout.direct[1].kind != ScarlettRootDescKind::RootCbv || parsed_layout.direct[1].space != 3u ||
            parsed_layout.param_dwords != layout_a.param_dwords || !parsed_layout.resource_heap_indexed ||
            parsed_layout.sampler_heap_indexed || tampered_ok || short_ok || !ok_b ||
            parsed_b.fingerprint != layout_b.fingerprint || !parsed_b.direct.empty() || !parsed_b.sampler_heap_indexed) {
            std::fprintf(stderr, "[FAIL] PKT-13 corpus layout record round trip (line='%s' ok=%d tampered=%d short=%d)\n",
                         line.c_str(), ok ? 1 : 0, tampered_ok ? 1 : 0, short_ok ? 1 : 0);
            std::filesystem::remove_all(temp_dir, ec);
            return false;
        }
    }
    {
        ShaderCorpusHarvester harv3;
        harv3.SetDirectory(temp_dir);
        (void)harv3.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVSLayout", &layout_a);
        (void)harv3.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVSLayout", &layout_a);
        (void)harv3.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVSLayout", &layout_b);
        ShaderCorpusHarvester harv4;  // A later session finds both records on disk.
        harv4.SetDirectory(temp_dir);
        (void)harv4.RecordBlob(vs_blob.data(), vs_blob.size(), ShaderStage::Vertex, "UnitVSLayout", &layout_a);
        std::size_t lines = 0u;
        std::filesystem::path sidecar;
        for (const auto& ent : std::filesystem::directory_iterator(temp_dir, ec))
            if (ent.path().extension() == ".layouts") sidecar = ent.path();
        std::ifstream in(sidecar);
        for (std::string l; std::getline(in, l);) lines += l.empty() ? 0u : 1u;
        in.close();
        std::uint32_t rejected = 0u;
        auto blob_path = sidecar;
        blob_path.replace_extension(".dxbc");
        const auto loaded = LoadCorpusLayouts(blob_path, rejected);
        if (harv3.GetStats().layouts_written != 2u || harv4.GetStats().layouts_written != 0u || lines != 2u ||
            loaded.size() != 2u || rejected != 0u || !std::filesystem::exists(blob_path) ||
            loaded[0].fingerprint != layout_a.fingerprint || loaded[1].fingerprint != layout_b.fingerprint) {
            std::fprintf(stderr, "[FAIL] PKT-13 corpus layout harvest (written=%llu/%llu lines=%zu loaded=%zu rejected=%u)\n",
                         harv3.GetStats().layouts_written, harv4.GetStats().layouts_written, lines, loaded.size(), rejected);
            std::filesystem::remove_all(temp_dir, ec);
            return false;
        }
        std::ofstream(sidecar, std::ios::app) << "L1 0000000000000000 0 - -\n";  // stale record
    }

    // 2. ScanCorpusDirectory + FormatCorpusReport mit aktivem ShaderRecompiler
    ShaderRecompiler recomp;
    recomp.Initialize(temp_dir / "cache");
    ShaderCorpusReport rep{};
    const std::size_t scanned = ScanCorpusDirectory(temp_dir, &recomp, rep);
    const std::string text_rep = FormatCorpusReport(rep);
    std::filesystem::remove_all(temp_dir, ec);
    if (scanned != 2u || rep.total_blobs != 2u || rep.recompile_succeeded != 2u ||
        rep.unknown_rdna2_insts != 0u || text_rep.find("Shader Corpus Analysis Report") == std::string::npos ||
        rep.layout_variants_attempted != 2u || rep.layout_variants_succeeded != 2u || rep.layout_variants_failed != 0u ||
        rep.layout_records_rejected != 1u ||
        text_rep.find("Recorded root layouts: Attempted: 2 | Succeeded: 2 | Failed: 0 | rejected records: 1") ==
            std::string::npos) {
        std::fprintf(stderr, "[FAIL] PKT-13 ScanCorpusDirectory failed (scanned=%zu ok=%u unk=%llu layouts=%u/%u/%u rej=%u)\n",
                     scanned, rep.recompile_succeeded, rep.unknown_rdna2_insts, rep.layout_variants_attempted,
                     rep.layout_variants_succeeded, rep.layout_variants_failed, rep.layout_records_rejected);
        return false;
    }

    // 3. Echte DXIL-Kompilierung ueber +0x2B0 Basis-Stream -> +0x1B8 CreateDerivedPipelineStateX (Stride 0x14C)
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, nullptr, xsx::d3d::kIidID3D12Device11, &dev_raw)) || !dev_raw) {
        std::fprintf(stderr, "[FAIL] PKT-13 D3D12XboxCreateDevice failed\n");
        return false;
    }
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    VtblCall<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev_raw, 0x00)(
        dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));

    struct alignas(void*) BaseGfxStream {
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS> vs;
        StreamSubobject<D3D12_SHADER_BYTECODE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS> ps;
        StreamSubobject<D3D12_RASTERIZER_DESC, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER> rast;
        StreamSubobject<D3D12_PRIMITIVE_TOPOLOGY_TYPE, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY> topo;
        StreamSubobject<D3D12_RT_FORMAT_ARRAY, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS> rtf;
    } gstream{};
    gstream.vs.inner = {vs_blob.data(), vs_blob.size()};
    gstream.ps.inner = {ps_blob.data(), ps_blob.size()};
    gstream.rast.inner = {D3D12_FILL_MODE_SOLID, D3D12_CULL_MODE_BACK, FALSE, 0, 0.0f, 0.0f, TRUE, FALSE, FALSE, 0,
                          D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF};
    gstream.topo.inner = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gstream.rtf.inner.NumRenderTargets = 1u;
    gstream.rtf.inner.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;

    D3D12_PIPELINE_STATE_STREAM_DESC gs_desc{sizeof(gstream), &gstream};
    void* base_pso = nullptr;
    const HRESULT hr_base = VtblCall<HRESULT(WINAPI*)(void*, const D3D12_PIPELINE_STATE_STREAM_DESC*, REFIID, void**)>(
        dev_raw, 0x2B0)(dev_raw, &gs_desc, xsx::d3d::kIidID3D12PipelineState, &base_pso);

    // Override Stride 0x14C: type=1 (Rasterizer), CullMode = NONE
    std::uint8_t ov_buf[0x14C]{};
    const std::uint32_t ov_type = 1u;
    std::memcpy(ov_buf, &ov_type, 4u);
    D3D12_RASTERIZER_DESC ov_rast = gstream.rast.inner;
    ov_rast.CullMode = D3D12_CULL_MODE_NONE;
    std::memcpy(ov_buf + 4u, &ov_rast, sizeof(ov_rast));

    void* derived_pso = nullptr;
    const HRESULT hr_der = VtblCall<HRESULT(WINAPI*)(void*, void*, UINT, const void*, REFIID, void**)>(
        dev_raw, 0x1B8)(dev_raw, base_pso, 1u, ov_buf, xsx::d3d::kIidID3D12PipelineState, &derived_pso);

    xsx::d3d::XsxD3D12Telemetry tel{};
    if (diag) diag->GetTelemetry(&tel);

    using RelFn = ULONG(WINAPI*)(void*);
    if (derived_pso) VtblCall<RelFn>(derived_pso, 0x10)(derived_pso);
    if (base_pso) VtblCall<RelFn>(base_pso, 0x10)(base_pso);
    if (diag) diag->Release();
    VtblCall<RelFn>(dev_raw, 0x10)(dev_raw);

    if (FAILED(hr_base) || FAILED(hr_der) || !base_pso || !derived_pso || tel.native_pso_count < 2ULL) {
        std::fprintf(stderr, "[FAIL] PKT-13 Derived PSO (+0x1B8) native compilation failed: base=0x%08lX der=0x%08lX nat=%llu\n",
                     static_cast<unsigned long>(hr_base), static_cast<unsigned long>(hr_der), tel.native_pso_count);
        return false;
    }

    std::printf("[PASS] PKT-13 ShaderCorpusHarvester, Analyzer & Derived PSO (+0x1B8, native_psos=%llu) verified\n",
                tel.native_pso_count);
    return true;
}

bool TestPkt14ScarlettRootAbiAndGfx10Descriptors(const std::filesystem::path& bin_dir) {
    // 1. AMD gfx10 V# (Raw, Structured & Typed) Roundtrip
    {
        std::uint32_t v_raw[4]{}, v_struct[4]{}, v_typed[4]{};
        EncodeGfx10VSharp(0x0000000412340000ULL, 0u, 4096u, DXGI_FORMAT_UNKNOWN, true, v_raw);
        EncodeGfx10VSharp(0x0000000420000000ULL, 48u, 128u, DXGI_FORMAT_UNKNOWN, false, v_struct);
        EncodeGfx10VSharp(0x0000000430000000ULL, 0u, 1024u, DXGI_FORMAT_R32G32B32A32_FLOAT, false, v_typed);

        DecodedGfx10BufferDesc d_raw{}, d_struct{}, d_typed{};
        if (!DecodeGfx10VSharp(v_raw, d_raw) || !d_raw.is_raw ||
            d_raw.gpu_va != 0x0000000412340000ULL || d_raw.srv_desc.Buffer.NumElements != 1024u ||
            !DecodeGfx10VSharp(v_struct, d_struct) || !d_struct.is_structured ||
            d_struct.stride != 48u || d_struct.srv_desc.Buffer.NumElements != 128u ||
            !DecodeGfx10VSharp(v_typed, d_typed) || !d_typed.is_typed ||
            d_typed.format != DXGI_FORMAT_R32G32B32A32_FLOAT || d_typed.srv_desc.Buffer.NumElements != 64u) {
            std::fprintf(stderr, "[FAIL] PKT-14 gfx10 V# decoder roundtrip failed\n");
            return false;
        }
    }

    // 2. AMD gfx10 T# (2D BC7_SRGB + Cube RGBA16F) & S# (Anisotropic + Comparison) Roundtrip
    {
        std::uint32_t t_2d[8]{}, t_cube[8]{};
        EncodeGfx10TSharp2D(0x0000000500100000ULL, 1920u, 1080u, 1u, 0u, 5u,
                            DXGI_FORMAT_BC7_UNORM_SRGB, 9u, false, t_2d);
        EncodeGfx10TSharp2D(0x0000000500800000ULL, 512u, 512u, 6u, 1u, 4u,
                            DXGI_FORMAT_R16G16B16A16_FLOAT, 12u, true, t_cube);

        DecodedGfx10ImageDesc di_2d{}, di_cube{};
        if (!DecodeGfx10TSharp(t_2d, di_2d) || di_2d.gpu_va != 0x0000000500100000ULL ||
            di_2d.width != 1920u || di_2d.height != 1080u || di_2d.mip_levels != 5u ||
            di_2d.format != DXGI_FORMAT_BC7_UNORM_SRGB || di_2d.swizzle_mode != 9u ||
            di_2d.srv_desc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURE2D ||
            !DecodeGfx10TSharp(t_cube, di_cube) || di_cube.width != 512u ||
            di_cube.base_level != 1u || di_cube.mip_levels != 4u ||
            di_cube.format != DXGI_FORMAT_R16G16B16A16_FLOAT ||
            di_cube.srv_desc.ViewDimension != D3D12_SRV_DIMENSION_TEXTURECUBE) {
            std::fprintf(stderr, "[FAIL] PKT-14 gfx10 T# decoder roundtrip failed\n");
            return false;
        }

        D3D12_SAMPLER_DESC s_in{};
        s_in.Filter = D3D12_FILTER_COMPARISON_ANISOTROPIC;
        s_in.AddressU = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        s_in.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s_in.AddressW = D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        s_in.MipLODBias = -0.5f;
        s_in.MaxAnisotropy = 16u;
        s_in.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        s_in.MinLOD = 0.0f;
        s_in.MaxLOD = 12.0f;
        std::uint32_t s_words[4]{};
        EncodeGfx10SSharp(s_in, s_words);
        DecodedGfx10SamplerDesc ds{};
        if (!DecodeGfx10SSharp(s_words, ds) ||
            ds.sampler_desc.Filter != D3D12_FILTER_COMPARISON_ANISOTROPIC ||
            ds.sampler_desc.MaxAnisotropy != 16u ||
            ds.sampler_desc.ComparisonFunc != D3D12_COMPARISON_FUNC_LESS_EQUAL ||
            ds.sampler_desc.AddressU != D3D12_TEXTURE_ADDRESS_MODE_WRAP ||
            ds.sampler_desc.AddressV != D3D12_TEXTURE_ADDRESS_MODE_CLAMP ||
            ds.sampler_desc.AddressW != D3D12_TEXTURE_ADDRESS_MODE_MIRROR) {
            std::fprintf(stderr, "[FAIL] PKT-14 gfx10 S# decoder roundtrip failed\n");
            return false;
        }
    }

    // 3. Synthetisches FSSM-Compute-Modul mit META kind=0 (RootConstants b0 -> s[6:7]),
    // META kind=5 (SV_GroupID -> s[10:12]) und RSRC 0x303 (RWByteAddressBuffer u0 @ s4+0x10)
    // auf echter GPU ausfuehren: out[gid.x] = s[6] + s[7] * gid.x
    std::vector<std::uint8_t> fssm(0x280u, 0u);
    std::memcpy(fssm.data(), "FSSM", 4u);
    const std::uint32_t fver = 0x00000101u;
    const std::uint64_t fpay = fssm.size() - 0x10u;
    const std::uint64_t slot_cnt = 6ULL;
    std::memcpy(fssm.data() + 0x04u, &fver, 4u);
    std::memcpy(fssm.data() + 0x08u, &fpay, 8u);
    std::memcpy(fssm.data() + 0x10u, &slot_cnt, 8u);
    for (std::size_t i = 0; i < 12u; ++i) {
        const std::uint64_t dead = (i == 11u) ? 0xB0ULL : 0xDEADBEEFDEADBEEFULL;
        std::memcpy(fssm.data() + 0x18u + i * 8u, &dead, 8u);
    }

    // Code: s_load_dwordx4 s[0:3], s[4:5], 0x20; v0 = gid.x (s[10]); v1 = s[6] + s[7]*gid.x; store(gid.x*4, v1)
    const std::vector<std::uint32_t> fssm_code = {
        0xD5801111u, 0x03FF2222u, 0x12345678u,
        0xD5803333u, 0x03FE4444u, 0x87654321u,
        0xF4080002u, 0xFA000020u,              // s_load_dwordx4 s[0:3], s[4:5], 0x20 (Xbox 32B Slot +1)
        EncSop2(38u, 8u, 10u, 7u),             // s_mul_i32 s8, s7, s10 (gfx10 op=38)
        EncSop2(0u, 8u, 8u, 6u),               // s_add_u32 s8, s6, s8
        EncSop2(30u, 9u, 2u | 128u, 10u),      // s_lshl_b32 s9, s10, 2 (gfx10 op=30)
        EncVop1(1u, 0u, 9u),                   // v_mov_b32 v0, s9 (byte offset)
        EncVop1(1u, 1u, 8u),                   // v_mov_b32 v1, s8 (value)
        EncMubuf0(28u, true, 0u), EncMubuf1(0u, 1u, 0u), // buffer_store_dword v1, v0, s[0:3], 0 offen
        EncSopp(1u, 0)                         // s_endpgm
    };
    const std::uint64_t code_off = 0x130ULL; // abs = 0x140
    const std::uint64_t code_sz = fssm_code.size() * 4ULL;
    const std::uint64_t meta_off = code_off + code_sz;
    const std::uint32_t meta_cnt = 2u;
    const std::uint64_t rsrc_off = meta_off + meta_cnt * 20ULL;
    const std::uint32_t rsrc_cnt = 1u;
    const std::uint64_t str_off = 0xDEADBEEFDEADBEEFULL;
    std::memcpy(fssm.data() + 0xB0u + 0x10u, &code_off, 8u);
    std::memcpy(fssm.data() + 0xB0u + 0x18u, &code_sz, 8u);
    std::memcpy(fssm.data() + 0xB0u + 0x38u, &meta_off, 8u);
    std::memcpy(fssm.data() + 0xB0u + 0x40u, &rsrc_off, 8u);
    std::memcpy(fssm.data() + 0xB0u + 0x48u, &meta_cnt, 4u);
    std::memcpy(fssm.data() + 0xB0u + 0x4Cu, &rsrc_cnt, 4u);
    std::memcpy(fssm.data() + 0xB0u + 0x70u, &str_off, 8u);
    std::memcpy(fssm.data() + 0x10u + code_off, fssm_code.data(), static_cast<std::size_t>(code_sz));

    // META[0]: kind=0 (RootConstants), f2=2 dwords, f3=0 (b0), f4=0x106 (root_param=1, start_sgpr=6)
    // META[1]: kind=5 (Compute GID base), f2=1, f3=0, f4=10 (s10..s12)
    const std::uint32_t meta_words[10] = {
        0u, 0u, 2u, 0u, 0x106u,
        5u, 0u, 1u, 0u, 10u
    };
    std::memcpy(fssm.data() + 0x10u + meta_off, meta_words, sizeof(meta_words));

    // RSRC[0]: class=0x303 (Table UAV), dword_off=8 (0x20 B = Slot +1), reg=0 (u0), stride=1, packed=0x000404 (root=0, s4, 4dw)
    const std::uint32_t rsrc_words[5] = {0x303u, 8u, 0u, 1u, 0x000404u};
    std::memcpy(fssm.data() + 0x10u + rsrc_off, rsrc_words, sizeof(rsrc_words));

    PsvResourceBinding psv_uav{7u, 0u, 0u, 0u, 11u, 0u}; // UavRaw u0, space0
    PsvResourceBinding psv_cbv{2u, 0u, 0u, 0u, 13u, 0u}; // Cbv b0, space0
    ParsedShaderContainer synth{};
    synth.kind = ContainerKind::ScarlettXdatFssm;
    synth.stage = ShaderStage::Compute;
    synth.resources = {psv_uav, psv_cbv};
    if (!ParseFssmModule(fssm.data(), fssm.size(), synth.resources, synth.root_abi, synth.rdna2_words) ||
        !synth.root_abi.has_fssm_abi || synth.root_abi.compute_gid_sgpr != 10 ||
        synth.root_abi.root_constants.size() != 1u || synth.root_abi.table_bindings.size() != 1u) {
        std::fprintf(stderr, "[FAIL] PKT-14 ParseFssmModule failed on synthetic CS\n");
        return false;
    }

    const auto dec_insts = DecodeRdna2Program(synth.rdna2_words);
    const auto ssa = BuildSsaProgram(ShaderStage::Compute, dec_insts);
    const auto hlsl = EmitHlslFromSsa(synth, ssa, 6u);
    const auto dxc = CompileHlslToSignedDxil(hlsl.source, hlsl.entry_point, ShaderStage::Compute, 6u);
    if (!dxc.success || dxc.bytecode.empty()) {
        std::fprintf(stderr, "[FAIL] PKT-14 DXC compile of FSSM RootABI CS failed: %s\n", dxc.errors.c_str());
        return false;
    }

    // Auf GPU mit nativer RootSignature (Param 0: UAV DescriptorTable u0, Param 1: 2x 32BitConstants b0) ausfuehren
    void* dev_raw = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, nullptr, xsx::d3d::kIidID3D12Device11, &dev_raw)) || !dev_raw) {
        return false;
    }
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    VtblCall<HRESULT(WINAPI*)(void*, REFIID, void**)>(dev_raw, 0x00)(
        dev_raw, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag));
    ID3D12Device* nat_dev = diag->GetNativeDevice();

    D3D12_DESCRIPTOR_RANGE1 uav_rng{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE, 0u};
    D3D12_ROOT_PARAMETER1 rps[5]{};
    rps[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rps[0].DescriptorTable = {1u, &uav_rng};
    rps[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rps[1].Constants = {0u, 0u, 2u};
    rps[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rps[2].Constants = {999u, 31u, 1u};
    rps[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    rps[3].Descriptor = {999u, 31u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    rps[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rps[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    rps[4].Descriptor = {998u, 31u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE};
    rps[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    const D3D12_ROOT_SIGNATURE_FLAGS rsf = static_cast<D3D12_ROOT_SIGNATURE_FLAGS>(
        D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
        D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED);
    D3D12_VERSIONED_ROOT_SIGNATURE_DESC vrsd{};
    vrsd.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
    vrsd.Desc_1_1 = {5u, rps, 0u, nullptr, rsf};

    HMODULE h_d3d12_xs = GetModuleHandleW(L"d3d12_xs.dll");
    using PfnSerV = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    auto p_serv = h_d3d12_xs ? reinterpret_cast<PfnSerV>(GetProcAddress(h_d3d12_xs, "D3D12SerializeVersionedRootSignature")) : nullptr;
    ID3DBlob* rsb = nullptr;
    if (!p_serv || FAILED(p_serv(&vrsd, &rsb, nullptr)) || !rsb) {
        std::fprintf(stderr, "[FAIL] PKT-14 D3D12SerializeVersionedRootSignature failed\n");
        diag->Release();
        VtblCall<ULONG(WINAPI*)(void*)>(dev_raw, 0x10)(dev_raw);
        return false;
    }
    ID3D12RootSignature* rs = nullptr;
    nat_dev->CreateRootSignature(0u, rsb->GetBufferPointer(), rsb->GetBufferSize(), IID_PPV_ARGS(&rs));
    rsb->Release();

    D3D12_COMPUTE_PIPELINE_STATE_DESC cpd{};
    cpd.pRootSignature = rs;
    cpd.CS = {dxc.bytecode.data(), dxc.bytecode.size()};
    ID3D12PipelineState* pso = nullptr;
    const HRESULT phr = nat_dev->CreateComputePipelineState(&cpd, IID_PPV_ARGS(&pso));

    D3D12_HEAP_PROPERTIES hp_def{D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_HEAP_PROPERTIES hp_rb{D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1u, 1u};
    D3D12_RESOURCE_DESC bd{D3D12_RESOURCE_DIMENSION_BUFFER, 0u, 256u, 1u, 1u, 1u, DXGI_FORMAT_UNKNOWN, {1u, 0u},
                           D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_RESOURCE_DESC rbd = bd;
    rbd.Width = 512u;
    rbd.Flags = D3D12_RESOURCE_FLAG_NONE;
    auto hp_upload = hp_rb;
    hp_upload.Type = D3D12_HEAP_TYPE_UPLOAD;
    ID3D12Resource* raw_offsets = nullptr;
    if (FAILED(nat_dev->CreateCommittedResource(&hp_upload, D3D12_HEAP_FLAG_NONE, &rbd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&raw_offsets)))) return false;
    void* raw_data = nullptr;
    if (FAILED(raw_offsets->Map(0, nullptr, &raw_data))) { raw_offsets->Release(); return false; }
    std::memset(raw_data, 0, static_cast<size_t>(rbd.Width));
    static_cast<UINT*>(raw_data)[2] = 8;
    raw_offsets->Unmap(0, nullptr);
    ID3D12Resource* uav_buf = nullptr;
    ID3D12Resource* rb_buf = nullptr;
    nat_dev->CreateCommittedResource(&hp_def, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&uav_buf));
    nat_dev->CreateCommittedResource(&hp_rb, D3D12_HEAP_FLAG_NONE, &rbd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb_buf));

    D3D12_DESCRIPTOR_HEAP_DESC dhd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8u, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0u};
    ID3D12DescriptorHeap* dheap = nullptr;
    nat_dev->CreateDescriptorHeap(&dhd, IID_PPV_ARGS(&dheap));
    const UINT inc_sz = nat_dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE slot2_cpu = dheap->GetCPUDescriptorHandleForHeapStart();
    slot2_cpu.ptr += static_cast<SIZE_T>(2u * inc_sz); // _xsx_tbl_0 (=1) + Slot +1 (0x20>>5) = Heap-Index 2
    D3D12_UNORDERED_ACCESS_VIEW_DESC uvd{};
    uvd.Format = DXGI_FORMAT_R32_TYPELESS;
    uvd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    uvd.Buffer.NumElements = 64u;
    uvd.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    nat_dev->CreateUnorderedAccessView(uav_buf, nullptr, &uvd, slot2_cpu);

    D3D12_COMMAND_QUEUE_DESC qd{D3D12_COMMAND_LIST_TYPE_DIRECT, 0, D3D12_COMMAND_QUEUE_FLAG_NONE, 0u};
    ID3D12CommandQueue* q = nullptr;
    ID3D12CommandAllocator* ca = nullptr;
    ID3D12GraphicsCommandList* cl = nullptr;
    nat_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&q));
    nat_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&ca));
    nat_dev->CreateCommandList(0u, D3D12_COMMAND_LIST_TYPE_DIRECT, ca, pso, IID_PPV_ARGS(&cl));

    ID3D12DescriptorHeap* heaps[1] = {dheap};
    cl->SetDescriptorHeaps(1u, heaps);
    cl->SetComputeRootSignature(rs);
    D3D12_GPU_DESCRIPTOR_HANDLE slot1_gpu = dheap->GetGPUDescriptorHandleForHeapStart();
    slot1_gpu.ptr += static_cast<UINT64>(1u * inc_sz);
    cl->SetComputeRootDescriptorTable(0u, slot1_gpu);
    const std::uint32_t root_consts[2] = {1000u, 37u};
    cl->SetComputeRoot32BitConstants(1u, 2u, root_consts, 0u);
    cl->SetComputeRoot32BitConstant(2u, 1u, 0u); // _xsx_tbl_0 = 1
    cl->SetComputeRootShaderResourceView(3, raw_offsets->GetGPUVirtualAddress());
    cl->SetComputeRootConstantBufferView(4, raw_offsets->GetGPUVirtualAddress() + 256ULL);
    cl->Dispatch(3u, 1u, 1u);

    D3D12_RESOURCE_BARRIER bar{};
    bar.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    bar.Transition = {uav_buf, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE};
    cl->ResourceBarrier(1u, &bar);
    cl->CopyBufferRegion(rb_buf, 0ULL, uav_buf, 8ULL, 16ULL);
    cl->Close();
    ID3D12CommandList* cls[1] = {cl};
    q->ExecuteCommandLists(1u, cls);
    WaitQueueGpu(nat_dev, q);

    std::uint32_t out_v[3]{};
    void* mp = nullptr;
    if (SUCCEEDED(rb_buf->Map(0u, nullptr, &mp)) && mp) {
        std::memcpy(out_v, mp, sizeof(out_v));
        rb_buf->Unmap(0u, nullptr);
    }

    cl->Release();
    ca->Release();
    q->Release();
    dheap->Release();
    raw_offsets->Release();
    rb_buf->Release();
    uav_buf->Release();
    if (pso) pso->Release();
    rs->Release();
    diag->Release();
    VtblCall<ULONG(WINAPI*)(void*)>(dev_raw, 0x10)(dev_raw);

    if (FAILED(phr) || out_v[0] != 1000u || out_v[1] != 1037u || out_v[2] != 1074u) {
        std::fprintf(stderr, "[FAIL] PKT-14 FSSM RootABI GPU execution failed: hr=0x%08lX out=[%u, %u, %u]\n",
                     static_cast<unsigned long>(phr), out_v[0], out_v[1], out_v[2]);
        return false;
    }

    (void)bin_dir;
    std::printf("[PASS] PKT-14 Scarlett FSSM Root-ABI (RootConstants + GID@s10 + Table@s4 -> [%u,%u,%u]) & gfx10 T#/V#/S# verified\n",
                out_v[0], out_v[1], out_v[2]);
    return true;
}

bool TestPkt15StrictDropValidationAndCache(const std::filesystem::path& bin_dir) {
    const auto tmp_cache = bin_dir / ("pkt15_strict_cache_tmp_" + std::to_string(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(tmp_cache, ec);

    // 1. Unbekanntes Encoding/Opcode (0xFFFFFFFFu) + gueltiger Store + s_endpgm
    const auto unk_blob = BuildSyntheticAcccDxbc(
        ShaderStage::Compute, {}, {},
        {0xFFFFFFFFu, EncVop1(0x01u, 0u, 130u), EncMubuf0(28u, false, 0u), EncMubuf1(0u, 0u, 0u), EncSopp(0x01u, 0)});

    // Standard (Ausfuehrung): eine unvollstaendige Uebersetzung wird abgelehnt.
    {
        ShaderRecompiler rec_default;
        rec_default.Initialize({}, 6u);
        const auto rr_default = rec_default.Recompile(unk_blob.data(), unk_blob.size(), ShaderStage::Compute);
        if (!rec_default.IsStrictValidation() || rr_default.success || rr_default.dropped_inst_count != 1u) {
            std::fprintf(stderr, "[FAIL] PKT-15 default recompiler accepted a translation with dropped instructions\n");
            return false;
        }
    }

    ShaderRecompiler rec;
    rec.Initialize(tmp_cache, 6u);
    rec.SetStrictValidation(false);

    // Diagnosemodus (ausdruecklich strict=false): zaehlt dropped_inst_count == 1, kompiliert und legt .dxilc an
    const auto rr_rt = rec.Recompile(unk_blob.data(), unk_blob.size(), ShaderStage::Compute);
    if (!rr_rt.success || rr_rt.dropped_inst_count != 1u) {
        std::fprintf(stderr, "[FAIL] PKT-15 runtime drop counter mismatch: ok=%d dropped=%u\n",
                     rr_rt.success ? 1 : 0, rr_rt.dropped_inst_count);
        std::filesystem::remove_all(tmp_cache, ec);
        return false;
    }

    // Disk-Cache-Reload muss dropped_inst_count == 1 bewahren und im Strict-Modus hart fehlschlagen
    ShaderRecompiler rec_warm;
    rec_warm.Initialize(tmp_cache, 6u);
    rec_warm.SetStrictValidation(true);
    const auto rr_strict_cached = rec_warm.Recompile(unk_blob.data(), unk_blob.size(), ShaderStage::Compute);
    if (rr_strict_cached.success || rr_strict_cached.dropped_inst_count != 1u) {
        std::fprintf(stderr, "[FAIL] PKT-15 strict validation did not reject cached shader with dropped_insts=%u\n",
                     rr_strict_cached.dropped_inst_count);
        std::filesystem::remove_all(tmp_cache, ec);
        return false;
    }

    // 2. Kaltkompilierung im Strict-Modus bei SGPR ausserhalb [0, max_s=112) (s120) -> harter Fehler
    const auto oob_sgpr_blob = BuildSyntheticAcccDxbc(
        ShaderStage::Compute, {}, {},
        {EncSopk(0x00u, 120u, 42), EncSopp(0x01u, 0)});
    ShaderRecompiler rec_strict;
    rec_strict.Initialize({}, 6u);
    rec_strict.SetStrictValidation(true);
    const auto rr_oob = rec_strict.Recompile(oob_sgpr_blob.data(), oob_sgpr_blob.size(), ShaderStage::Compute);
    std::filesystem::remove_all(tmp_cache, ec);
    if (rr_oob.success || rr_oob.dropped_inst_count == 0u) {
        std::fprintf(stderr, "[FAIL] PKT-15 strict validation did not reject out-of-range SGPR (ok=%d dropped=%u)\n",
                     rr_oob.success ? 1 : 0, rr_oob.dropped_inst_count);
        return false;
    }

    // 3. Sauberer Shader im Strict-Modus -> success == true, dropped_inst_count == 0
    const auto clean_blob = BuildSyntheticAcccDxbc(
        ShaderStage::Compute, {}, {},
        {EncVop1(0x01u, 1u, 135u), EncMubuf0(28u, false, 0u), EncMubuf1(1u, 0u, 0u), EncSopp(0x01u, 0)});
    const auto rr_clean = rec_strict.Recompile(clean_blob.data(), clean_blob.size(), ShaderStage::Compute);
    if (!rr_clean.success || rr_clean.dropped_inst_count != 0u) {
        std::fprintf(stderr, "[FAIL] PKT-15 strict validation rejected clean shader (ok=%d dropped=%u diag=%s)\n",
                     rr_clean.success ? 1 : 0, rr_clean.dropped_inst_count, rr_clean.diagnostic.c_str());
        return false;
    }

    std::printf("[PASS] PKT-15 Strict shader validation (unknown opcode + OOB SGPR rejected, cache v4 drop count preserved)\n");
    return true;
}

bool TestPkt16Gfx10DecoderAndLlvmOracle(const std::filesystem::path& bin_dir) {
    // 1. Pruefe alle vormals fehlerhaften gfx10-Kodierungen (VINTRP=1dw, MIMG NSA=3dw, EXP=0x3E,
    //    MUBUF=0x38, MTBUF=0x3A, GLOBAL=0x37, SDWA=0xF9, DPP16=0xFA, DPP8=0xE9, Multi-s_endpgm + s_getpc-Pool)
    const std::vector<std::uint32_t> gfx10_probe = {
        0xC82C0C00u,                                 // 0 (1dw): v_interp_p1_f32_e32 v11, v0, attr3.x
        0xC80A0002u,                                 // 1 (1dw): v_interp_mov_f32_e32 v2, p0, attr0.x
        0xF0800F0Au, 0x0030000Bu, 0x0000000Au,       // 2..4 (3dw): image_sample v[0:3], [v11, v10], s[0:7], s[12:15] dmask:0xf dim:SQ_RSRC_IMG_2D (NSA)
        0xE8701000u, 0x00000605u,                    // 5..6 (2dw): tbuffer_load_format_x v6, v5, s[0:3], s0 format:[BUF_FMT_8_8_UNORM] offen
        0xDC288000u, 0x167D0006u,                    // 7..8 (2dw): global_load_ushort v22, v[6:7], off
        0x7E0414F9u, 0x0006051Bu,                    // 9..10 (2dw): v_cvt_f16_f32_sdwa v2, v27 dst_sel:WORD_1 dst_unused:UNUSED_PAD src0_sel:DWORD
        0x7E0602FAu, 0xFF0CB100u,                    // 11..12 (2dw): v_mov_b32_dpp v3, v0 quad_perm:[1,0,3,2] row_mask:0xf bank_mask:0xf bound_ctrl:1 fi:1
        0x1E0404E9u, 0xDE54C102u,                    // 13..14 (2dw): v_min_f32_dpp v2, v2, v2 dpp8:[1,0,3,2,5,4,7,6]
        0x422E2AF5u, 0x40400000u,                    // 15..16 (2dw): v_madak_f32 v23, -2.0, v21, 0x40400000 (Scarlett mad/mac)
        0xBF840001u,                                 // 17 (1dw): s_cbranch_scc0 1 -> target dw 19 (springt ueber erstes s_endpgm!)
        0xBF810000u,                                 // 18 (1dw): s_endpgm (frueher Exit — darf NICHT abbrechen!)
        0xF8001C0Fu, 0x01010000u,                    // 19..20 (2dw): exp mrt0, v0, v0, v1, v1 done compr vm (0x3E!)
        0xBF810000u,                                 // 21 (1dw): s_endpgm (letztes erreichbares s_endpgm!)
        // Scarlett s_getpc_b64 Konstantenpool-Footer [0xBF810000, N=2, c0, c1, 0xBF810000]:
        0xBF810000u, 2u, 0x3F800000u, 0x40000000u, 0xBF810000u
    };

    const auto dec = DecodeRdna2Program(gfx10_probe, false);
    if (dec.size() != 13u ||
        dec[0].encoding != InstEncoding::Vintrp || dec[0].word_count != 1u ||
        dec[1].encoding != InstEncoding::Vintrp || dec[1].word_count != 1u ||
        dec[2].encoding != InstEncoding::Mimg || dec[2].word_count != 3u || dec[2].mimg_nsa != 1u ||
        dec[3].encoding != InstEncoding::Mtbuf || dec[3].mtbuf_ufmt != 14u ||
        dec[4].encoding != InstEncoding::Global ||
        dec[5].sub_encoding != InstSubEncoding::Sdwa ||
        dec[6].sub_encoding != InstSubEncoding::Dpp16 ||
        dec[7].sub_encoding != InstSubEncoding::Dpp8 ||
        !dec[8].is_scarlett_mad_mac ||
        dec[11].encoding != InstEncoding::Exp || !dec[11].exp_compr || !dec[11].exp_vm ||
        dec[12].pc_dword != 21u) {
        std::fprintf(stderr, "[FAIL] PKT-16 gfx10 decoder structural check failed (size=%zu)\n", dec.size());
        return false;
    }

    // 2. Wave32 vs Wave64 Maskenbreite (v_add_co_u32 sdst=s75 ungerades SGPR in Wave32!)
    const std::vector<std::uint32_t> w32_probe = {
        0xD70F4B5Eu, 0x02007964u, // v_add_co_u32 v94, s75, v100, s60
        0xBF810000u
    };
    const auto dec_w32 = DecodeRdna2Program(w32_probe, true);
    if (dec_w32.size() != 2u || !dec_w32[0].is_vop3b ||
        dec_w32[0].sdst.reg_index != 75 || dec_w32[0].sdst.reg_width != 1u ||
        FormatRdna2Disassembly(dec_w32[0], true) != "v_add_co_u32 v94, s75, v100, s60") {
        std::fprintf(stderr, "[FAIL] PKT-16 Wave32 VOP3B sdst check failed: '%s'\n",
                     dec_w32.empty() ? "" : FormatRdna2Disassembly(dec_w32[0], true).c_str());
        return false;
    }

    // 3. Wenn llvm-mc.exe in build/_deps/llvm/bin vorhanden ist: Live-Orakel-Pruefung!
    const auto llvm_mc = bin_dir.parent_path() / "_deps" / "llvm" / "bin" / "llvm-mc.exe";
    std::error_code ec;
    if (std::filesystem::exists(llvm_mc, ec)) {
        std::vector<LlvmIsaShaderEntry> entries = {
            {"unit_gfx10_w64", false, gfx10_probe},
            {"unit_gfx10_w32", true, w32_probe}
        };
        LlvmIsaDiffReport rep{};
        if (!VerifyCorpusAgainstLlvmMc(llvm_mc, entries, rep) || !rep.Passed() ||
            rep.const_pool_shaders_verified != 1u || rep.scarlett_mad_mac_gfx1010_verified != 1u) {
            std::fprintf(stderr, "[FAIL] PKT-16 llvm-mc live oracle failed:\n%s\n",
                         FormatLlvmIsaDiffReport(rep).c_str());
            return false;
        }
        std::printf("[PASS] PKT-16 gfx10 decoder & live llvm-mc oracle verified (%llu insts, 0 diffs)\n",
                    static_cast<unsigned long long>(rep.total_instructions_checked));
    } else {
        // PKT-34 (RA D-09): without the tool only the structural checks ran; the live oracle is skipped, not passed.
        std::printf("[PASS] PKT-16 gfx10 decoder structural & disassembly checks verified\n");
        std::printf("[SKIP] PKT-16 live llvm-mc oracle: %ls not found\n", llvm_mc.c_str());
    }
    return true;
}

} // namespace

// Stores, atomics and GDS operations have effects outside the invocation; exports and LDS do not.
static bool TestGuestMemoryWrites() {
    using xsx::shader::GuestMemoryWrites;
    const auto classify = [](std::vector<std::uint32_t> words) {
        return xsx::shader::ClassifyGuestMemoryWrites(xsx::shader::DecodeRdna2Program(words, true));
    };
    constexpr std::uint32_t kDsAddU32 = 0x36u << 26;        // ds_add_u32, LDS
    constexpr std::uint32_t kGds = 1u << 17;                 // DS GDS bit
    const bool ok =
        classify({EncMubuf0(28u, true, 0u), EncMubuf1(3u, 4u, 0u), EncSopp(1u, 0)}) == GuestMemoryWrites::writes &&
        classify({EncExp0(0u, 0xFu, false, true), EncExp1(0u, 1u, 2u, 3u), EncSopp(1u, 0)}) == GuestMemoryWrites::none &&
        classify({kDsAddU32, 0u, EncSopp(1u, 0)}) == GuestMemoryWrites::none &&
        classify({kDsAddU32 | kGds, 0u, EncSopp(1u, 0)}) == GuestMemoryWrites::writes &&
        classify({}) == GuestMemoryWrites::unknown;
    if (!ok) std::fprintf(stderr, "[FAIL] Guest memory write classification\n");
    return ok;
}

static bool TestTextureAccessBounds() {
    ParsedShaderContainer shader;
    shader.kind = ContainerKind::ScarlettXdatFssm;
    shader.stage = ShaderStage::Pixel;
    shader.root_abi.has_fssm_abi = shader.root_abi.has_meta_section = true;
    shader.root_abi.root_tables.push_back({0, 8, false});
    ScarlettTableBinding image{};
    image.rsrc_class = 0x300u;
    image.psv_res_kind = 2;
    image.table_ptr_sgpr = 8;
    image.table_dword_offset = 0x140u / 4;
    shader.root_abi.table_bindings.push_back(image);
    constexpr unsigned load_desc = 0xf40c0004u, byte_offset = 0xfa000140u; // s_load_dwordx8 s[0:7], s[8:9], 0x140
    constexpr unsigned image_load = 0xf0001308u, args = 0x00001000u; // image_load v[16:17], v[0:1], s[0:7]
    const auto check = [&](std::initializer_list<unsigned> words, TextureAccess expected) {
        shader.rdna2_words = words;
        const auto actual = AnalyzeTextureAccess(shader);
        if (actual != expected) std::fprintf(stderr, "[FAIL] image descriptor provenance %u, expected %u\n",
                                             static_cast<unsigned>(actual), static_cast<unsigned>(expected));
        return actual == expected;
    };
    const auto end = EncSopp(1, 0);
    bool ok = check({load_desc, byte_offset, image_load, args, end}, TextureAccess::RootTables);
    const auto fixed = AnalyzeFixedTableAccess(shader);
    ok &= fixed.proven && fixed.MayUse(0, 10) && !fixed.MayUse(0, 7) && !fixed.MayUse(0, 64) &&
          fixed.SlotLimit(0) == 11 && fixed.SlotLimit(1) == 0;
    shader.root_abi.table_bindings.front().table_dword_offset = 64 * 8;
    shader.rdna2_words = {load_desc, 0xfa000800u, image_load, args, end};
    const auto high_slot = AnalyzeFixedTableAccess(shader);
    ok &= high_slot.proven && high_slot.MayUse(0, 64) && !high_slot.MayUse(0, 65) &&
          !high_slot.MayUse(0, 10) && high_slot.SlotLimit(0) == 65;
    shader.root_abi.table_bindings.front().table_dword_offset = image.table_dword_offset;
    ok &= check({load_desc, 0x04000140u, image_load, args, end}, TextureAccess::Unknown); // register offset
    ok &= !AnalyzeFixedTableAccess(shader).proven && AnalyzeFixedTableAccess(shader).MayUse(0, 7);
    ok &= check({load_desc, byte_offset, EncSopp(4, 1), 0xbe800380u, image_load, args, end}, TextureAccess::Unknown);
    ok &= !AnalyzeFixedTableAccess(shader).proven;
    ok &= check({load_desc, byte_offset, EncSopp(4, 1), EncSopp(0, 0), image_load, args, end}, TextureAccess::RootTables);
    ok &= AnalyzeFixedTableAccess(shader).proven;
    // A second path through this loop overwrites the previously valid descriptor.
    shader.rdna2_words = {load_desc, byte_offset, image_load, args, 0xbe800380u, EncSopp(4, -4), end};
    ok &= !AnalyzeFixedTableAccess(shader).proven;
    shader.rdna2_words = {load_desc, byte_offset, image_load, args, end};
    shader.root_abi.root_tables.push_back({1, 8, false});
    ok &= !AnalyzeFixedTableAccess(shader).proven;
    shader.root_abi.root_tables.pop_back();
    FixedTableAccess merged{true, {{std::uint64_t{1} << 5, 6}}};
    merged.Merge(fixed);
    ok &= merged.MayUse(0, 10) && merged.MayUse(0, 5) && !merged.MayUse(0, 7);
    merged.Merge(high_slot);
    ok &= merged.MayUse(0, 64) && merged.SlotLimit(0) == 65;
    merged.Merge({});
    ok &= merged.MayUse(0, 7);
    // The translated VS entry fetch is supplied by IA. A rooted dynamic load
    // can read the entire remaining heap. Unresolved heap bases stay opaque.
    constexpr UINT vertex_fetch = 0xbe802104u; // s_swappc_b64 s[0:1], s[4:5]
    shader.stage = ShaderStage::Vertex;
    shader.rdna2_words = {vertex_fetch, load_desc, byte_offset, image_load, args, end};
    auto submit = AnalyzeFixedTableAccess(shader);
    ok &= !submit.proven && submit.ProvesSubmittedAddressReads() && submit.tables.size() == 1 &&
          submit.tables[0].low_mask == (std::uint64_t{1} << 10);
    submit.Merge(high_slot);
    ok &= !submit.proven && submit.ProvesSubmittedAddressReads() && submit.tables[0].limit == 65;
    submit.Merge({});
    ok &= !submit.ProvesSubmittedAddressReads();
    shader.rdna2_words = {vertex_fetch, load_desc, 0x04000140u, image_load, args, end};
    const auto dynamic = AnalyzeFixedTableAccess(shader);
    ok &= !dynamic.proven && dynamic.ProvesSubmittedAddressReads() && dynamic.tables.size() == 1 &&
          dynamic.tables[0].limit == UINT32_MAX;
    shader.root_abi.bindless_res_heap_sgpr = 8;
    ok &= !AnalyzeFixedTableAccess(shader).ProvesSubmittedAddressReads();
    shader.root_abi.bindless_res_heap_sgpr = -1;
    shader.rdna2_words = {vertex_fetch, EncSopp(4, -2), end};
    ok &= !AnalyzeFixedTableAccess(shader).ProvesSubmittedAddressReads();
    shader.rdna2_words = {vertex_fetch, vertex_fetch, end};
    ok &= !AnalyzeFixedTableAccess(shader).ProvesSubmittedAddressReads();
    shader.stage = ShaderStage::Pixel;
    shader.rdna2_words = {vertex_fetch, load_desc, byte_offset, image_load, args, end};
    ok &= !AnalyzeFixedTableAccess(shader).ProvesSubmittedAddressReads();
    shader.root_abi.bindless_samp_heap_sgpr = 12;
    constexpr UINT load_sampler = 0xf4080406u; // s_load_dwordx4 s[16:19], s[12:13], s2
    shader.rdna2_words = {load_desc, byte_offset, load_sampler, 0x04000000u, image_load, args, end};
    const auto sampler = AnalyzeFixedTableAccess(shader);
    ok &= !sampler.proven && sampler.ProvesSubmittedAddressReads() && sampler.tables.size() == 1 &&
          sampler.tables[0].low_mask == (std::uint64_t{1} << 10);
    shader.root_abi.bindless_samp_heap_sgpr = -1;
    ok &= check({0xbe8a03ffu, image_load, end}, TextureAccess::None); // literal resembling an image opcode
    ok &= check({load_desc, byte_offset, EncSopp(4, 1), image_load, args, end}, TextureAccess::Unknown); // jumps into a second word
    ok &= check({load_desc, byte_offset, EncSopp(2, 20), image_load, args, end}, TextureAccess::Unknown);
    shader.root_abi.table_bindings.front().root_param_index = 1;
    ok &= check({load_desc, byte_offset, image_load, args, end}, TextureAccess::Unknown);
    shader.root_abi.table_bindings.front().root_param_index = 0;
    shader.root_abi.bindless_res_heap_sgpr = 8;
    ok &= check({load_desc, byte_offset, image_load, args, end}, TextureAccess::Unknown);
    return ok;
}

int main() {
    xsx::SetLogConsoleEnabled(false);
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    const auto bin_dir = std::filesystem::path(std::wstring(buf, len)).parent_path();

    bool ok = true;
    ok &= TestGuestMemoryWrites();
    ok &= TestTextureAccessBounds();
    ok &= TestRealGta6ContainersAndCache(bin_dir);
    ok &= TestGpuComputeAndGraphicsPsos();
    ok &= TestPkt11Rdna2Extensions();
    ok &= TestPkt13CorpusAndXboxPsoSlots(bin_dir);
    ok &= TestPkt14ScarlettRootAbiAndGfx10Descriptors(bin_dir);
    ok &= TestPkt15StrictDropValidationAndCache(bin_dir);
    ok &= TestPkt16Gfx10DecoderAndLlvmOracle(bin_dir);
    ok &= TestNativeComputeCache(bin_dir);
    ok &= TestPreparedPixelCache(bin_dir);
    ok &= xsx::shader::TestPkt17CpuVsGpuDifferentialOracle();
    ok &= xsx::shader::TestPkt18GraphicsIoAndGoldenImage();
    ok &= xsx::shader::TestQuadSampleMaskGuestPixels();
    ok &= xsx::shader::TestQuadMaskWritingGuestPixels();
    ok &= xsx::shader::TestNativeDxilRootTableScope();
    ok &= xsx::shader::TestPkt19DescriptorIndexAndWriteWatch();
    ok &= xsx::shader::TestPkt20AllowlistRectListAndUnmap(bin_dir);
    ok &= xsx::shader::TestPkt21Gfx10DetilingAndUmaCache(bin_dir);
    ok &= xsx::shader::TestPkt22AsyncPsoLibraryAndClzeroPatch(bin_dir);
    ok &= xsx::shader::TestPkt25CorrectnessFixes(bin_dir);
    ok &= xsx::shader::TestPkt33ShaderBundle(bin_dir);
    return ok ? 0 : 1;
}
