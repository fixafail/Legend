#include "common/logger.h"
#include "common/pe_inspect.h"

#include <windows.h>
#include <unknwn.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace {

std::filesystem::path GetBinDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, len)).parent_path();
}

bool CheckDllExports(const std::filesystem::path& bin_dir,
                     const wchar_t* dll_name,
                     const std::vector<const char*>& names,
                     const std::vector<std::uint16_t>& ordinals = {}) {
    const auto full = bin_dir / dll_name;
    HMODULE mod = LoadLibraryW(full.c_str());
    if (!mod) {
        std::fprintf(stderr, "[FAIL] Could not load %ls (err=%lu)\n", dll_name, GetLastError());
        return false;
    }

    bool ok = true;
    for (const char* name : names) {
        if (!GetProcAddress(mod, name)) {
            std::fprintf(stderr, "[FAIL] %ls missing export: %s\n", dll_name, name);
            ok = false;
        }
    }
    for (std::uint16_t ord : ordinals) {
        if (!GetProcAddress(mod, reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(ord)))) {
            std::fprintf(stderr, "[FAIL] %ls missing ordinal: #%u\n", dll_name, ord);
            ok = false;
        }
    }
    FreeLibrary(mod);
    if (ok) {
        std::printf("[PASS] %ls (%zu named, %zu ordinal checks)\n",
                    dll_name, names.size(), ordinals.size());
    }
    return ok;
}

bool TestXMemAndRuntime(const std::filesystem::path& bin_dir) {
    HMODULE xmem = LoadLibraryW((bin_dir / L"xmem.dll").c_str());
    if (!xmem) return false;
    using AllocFn = void* (WINAPI*)(std::size_t, std::uint64_t);
    using FreeFn = void (WINAPI*)(void*, std::uint64_t);
    using VAllocFn = void* (WINAPI*)(void*, std::size_t, DWORD, DWORD, std::uint64_t);
    // Test XMemVirtualQuery (3 params, 64-byte struct) + XMemGetWorkingSetStatistics (120-byte struct)
    struct XMemQInfo {
        MEMORY_BASIC_INFORMATION mbi;
        std::uint32_t xbox_flags;
        std::uint32_t mem_type;
        std::uint64_t reserved;
    };
    static_assert(sizeof(XMemQInfo) == 64);
    using VQueryFn = BOOL (WINAPI*)(HANDLE, const void*, XMemQInfo*);

    auto pAlloc = reinterpret_cast<AllocFn>(GetProcAddress(xmem, "XMemAlloc"));
    auto pFree = reinterpret_cast<FreeFn>(GetProcAddress(xmem, "XMemFree"));
    auto pVAlloc = reinterpret_cast<VAllocFn>(GetProcAddress(xmem, "XMemVirtualAlloc"));
    auto pVQuery = reinterpret_cast<VQueryFn>(GetProcAddress(xmem, "XMemVirtualQuery"));

    void* block = pAlloc ? pAlloc(4096, 0) : nullptr;
    if (!block || (reinterpret_cast<std::uintptr_t>(block) % 64) != 0) {
        std::fprintf(stderr, "[FAIL] XMemAlloc did not return 64-byte aligned block\n");
        FreeLibrary(xmem);
        return false;
    }
    std::memset(block, 0xA5, 4096);
    pFree(block, 0);

    void* vmem = pVAlloc ? pVAlloc(nullptr, 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, 0) : nullptr;
    XMemQInfo qinfo{};
    if (!vmem || !pVQuery || !pVQuery(GetCurrentProcess(), vmem, &qinfo) ||
        qinfo.mbi.RegionSize < 65536 || (qinfo.xbox_flags & 0x3u) != 0x3u) {
        std::fprintf(stderr, "[FAIL] XMemVirtualAlloc/XMemVirtualQuery roundtrip failed\n");
        if (vmem) VirtualFree(vmem, 0, MEM_RELEASE);
        FreeLibrary(xmem);
        return false;
    }
    VirtualFree(vmem, 0, MEM_RELEASE);
    FreeLibrary(xmem);

    HMODULE xgr = LoadLibraryW((bin_dir / L"xgameruntime.dll").c_str());
    if (!xgr) return false;
    using DevTypeFn = std::uint32_t (WINAPI*)();
    using ConsoleIdFn = HRESULT (WINAPI*)(std::size_t, char*, std::size_t*);
    auto pDev = reinterpret_cast<DevTypeFn>(GetProcAddress(xgr, "XSystemGetDeviceType"));
    auto pCid = reinterpret_cast<ConsoleIdFn>(GetProcAddress(xgr, "XSystemGetConsoleId"));
    char cid[64]{};
    std::size_t used = 0;
    if (!pDev || pDev() != 0x07 || !pCid || FAILED(pCid(sizeof(cid), cid, &used)) || used == 0) {
        std::fprintf(stderr, "[FAIL] xgameruntime functional baseline check failed\n");
        FreeLibrary(xgr);
        return false;
    }
    FreeLibrary(xgr);

    HMODULE d3d12xs = LoadLibraryW((bin_dir / L"d3d12_xs.dll").c_str());
    if (!d3d12xs) return false;
    struct RootSigDesc11 {
        UINT NumParameters;
        const void* pParameters;
        UINT NumStaticSamplers;
        const void* pStaticSamplers;
        UINT Flags;
    };
    struct VersionedRootSigDesc {
        UINT Version;
        RootSigDesc11 Desc_1_1;
    };
    using SerFn = HRESULT (WINAPI*)(const void*, void**, void**);
    auto pSer = reinterpret_cast<SerFn>(GetProcAddress(d3d12xs, "D3D12SerializeVersionedRootSignature"));
    VersionedRootSigDesc rs{};
    rs.Version = 2; // D3D_ROOT_SIGNATURE_VERSION_1_1
    IUnknown* blob = nullptr;
    IUnknown* err_blob = nullptr;
    const HRESULT hr_ser = pSer ? pSer(&rs, reinterpret_cast<void**>(&blob), reinterpret_cast<void**>(&err_blob)) : E_FAIL;
    if (err_blob) err_blob->Release();
    if (blob) blob->Release();
    FreeLibrary(d3d12xs);
    if (FAILED(hr_ser) || !blob) {
        std::fprintf(stderr, "[FAIL] d3d12_xs D3D12SerializeVersionedRootSignature forwarding failed (hr=0x%08lX)\n", hr_ser);
        return false;
    }

    std::printf("[PASS] XMem, xgameruntime & d3d12_xs functional checks\n");
    return true;
}

int RunProcessAndWait(const std::wstring& cmdline) {
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    std::wstring mutable_cmd = cmdline;
    if (!CreateProcessW(nullptr, mutable_cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        return -1;
    }
    // The launcher bounds each run with --timeout-ms (up to 45 min for the shader target). The driver waited only
    // 60 s and then read STILL_ACTIVE (259) of a run still in progress, which it left running. It now waits past the
    // longest launcher bound; a process still running then is ended and reported as such.
    DWORD exit_code = 1;
    if (WaitForSingleObject(pi.hProcess, 3000000) != WAIT_OBJECT_0) {
        std::fprintf(stderr, "[FAIL] a test process did not end within 50 min and was terminated: %ls\n", cmdline.c_str());
        TerminateProcess(pi.hProcess, 124);
        WaitForSingleObject(pi.hProcess, 10000);
        exit_code = 124;
    } else if (!GetExitCodeProcess(pi.hProcess, &exit_code)) {
        exit_code = 1;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return static_cast<int>(exit_code);
}

} // namespace

int main() {
    const auto bin_dir = GetBinDir();
    xsx::SetLogConsoleEnabled(false);

    bool ok = true;
    ok &= CheckDllExports(bin_dir, L"xmem.dll", {
        "XMemAlloc", "XMemAllocDefault", "XMemAllocatePhysicalPages", "XMemFree",
        "XMemFreeDefault", "XMemFreePhysicalPages", "XMemGetWorkingSetStatistics",
        "XMemIsToolsMemAvailable", "XMemMapPhysicalPages", "XMemMapPhysicalPagesScatter",
        "XMemNotifyUmaWrite", "XMemQueryUmaRangeState",
        "XMemTransferMemory", "XMemVirtualAlloc", "XMemVirtualQuery",
        "XMemWritePhysicalPages"
    });
    ok &= CheckDllExports(bin_dir, L"d3d12_xs.dll", {
        "D3D12ConfigureVirtualMemoryX", "D3D12CreateRootSignatureDeserializer",
        "D3D12SerializeVersionedRootSignature", "D3D12XboxCreateDevice"
    });
    ok &= CheckDllExports(bin_dir, L"xg_xs.dll", {"XGCreateTextureComputer", "XGSuggestSwizzleMode"});
    ok &= CheckDllExports(bin_dir, L"XCRDAPI.dll", {"DStorageGetFactory"});
    ok &= CheckDllExports(bin_dir, L"GameInput.dll", {"GameInputCreate"}, {1});
    ok &= CheckDllExports(bin_dir, L"chad.dll", {
        "XDspActivate", "XDspConnectWithMaximumStreamLimit", "XDspDeactivate",
        "XDspDisconnect", "XDspSubmitCommand"
    });
    ok &= CheckDllExports(bin_dir, L"xapu.dll", {
        "XApuConnect", "XApuDequeueResult", "XApuDisconnect",
        "XApuEnqueueCommand", "XApuGetResultCount"
    });
    ok &= CheckDllExports(bin_dir, L"AcpHal.dll", {
        "AcpHalAllocateShapeContexts", "AcpHalCreate", "AcpHalReleaseShapeContexts",
        "ApuAlloc", "ApuCreateHeap", "ApuFree", "ApuIsVirtualAddressValid",
        "ApuMapApuAddress", "ApuMapVirtualAddress"
    });
    ok &= CheckDllExports(bin_dir, L"xgameruntime.dll", {
        "DllCanUnloadNow", "InitializeApiImpl", "InitializeApiImplEx", "InitializeApiImplEx2",
        "QueryApiImpl", "UninitializeApiImpl", "XErrorReport", "XsxEnsureGameRuntimeLinked",
        "XGameRuntimeInitialize", "XGameRuntimeUninitialize", "XSystemGetConsoleId",
        "XSystemGetDeviceType", "XGameUiShowPlayerProfileCardAsync", "XGameUiShowTextEntryAsync",
        "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync",
        "XNetworkingQuerySecurityInformationForUrlAsync",
        "XStoreAcquireLicenseForDurablesAsync", "XStoreAcquireLicenseForPackageAsync",
        "XStoreGetUserCollectionsIdAsync", "XStoreGetUserPurchaseIdAsync",
        "XStoreQueryAssociatedProductsAsync", "XStoreQueryConsumableBalanceRemainingAsync",
        "XStoreQueryEntitledProductsAsync", "XStoreQueryGameLicenseAsync",
        "XStoreReportConsumableFulfillmentAsync", "XStoreShowProductPageUIAsync",
        "XStoreShowPurchaseUIAsync", "XStoreShowRedeemTokenUIAsync",
        "XUserGetTokenAndSignatureAsync", "XUserResolvePrivilegeWithUiAsync"
    });
    ok &= CheckDllExports(bin_dir, L"libHttpClient.GDK.dll", {
        "HCInitialize", "HCCleanupAsync", "HCHttpCallCreate", "HCHttpCallCloseHandle",
        "HCHttpCallPerformAsync", "HCHttpCallResponseGetStatusCode",
        "HCHttpCallResponseGetNetworkErrorCode"
    });
    ok &= CheckDllExports(bin_dir, L"XboxBvhBuilder.dll", {
        "??0XboxBvhBuilder@@QEAA@PEAUID3D12Device11@@_N@Z",
        "??1XboxBvhBuilder@@QEAA@XZ",
        "?BuildRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@IPEBUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC@@@Z",
        "?BuildRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList6@@IPEBUD3D12XBOX_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_BATCHED_DESC2@@@Z",
        "?CopyRaytracingAccelerationStructure@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@_K1W4D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE@@@Z",
        "?CpuValidateResultX@XboxBvhBuilder@@QEAAXPEAUID3D12GraphicsCommandList4@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
        "?GetRaytracingAccelerationStructurePrebuildInfo@XboxBvhBuilder@@QEAAXPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS@@PEBUD3D12XBOX_XDXR_STREAM_DESC@@PEAUD3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO@@@Z",
        "?RehydrateRaytracingAccelerationStructureBatched2X@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@PEB_K@Z",
        "?RehydrateRaytracingAccelerationStructureBatchedX@XboxBvhBuilder@@QEAAJPEAUID3D12GraphicsCommandList8@@IPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
        "?RehydrateRaytracingAccelerationStructureX@XboxBvhBuilder@@QEAAJPEAUID3D12Device11@@PEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z",
        "?Set64BitMortonCodes@XboxBvhBuilder@@QEAAX_N@Z",
        "?ValidateRehydrateAccelerationStructureBuildDesc@XboxBvhBuilder@@QEAAJPEBUD3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC@@@Z"
    }, {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
    ok &= CheckDllExports(bin_dir, L"amd_fidelityfx_loader_xbox.dll", {
        "ffxConfigure", "ffxCreateContext", "ffxDestroyContext", "ffxDispatch", "ffxQuery"
    }, {1, 2, 3, 4, 5});

    ok &= TestXMemAndRuntime(bin_dir);

    const std::filesystem::path launcher = bin_dir / L"xsx_launcher.exe";
    wchar_t own_path[32768]{};
    if (!GetModuleFileNameW(nullptr, own_path, static_cast<DWORD>(std::size(own_path))) ||
        RunProcessAndWait(L"\"" + launcher.wstring() + L"\" --run-controlled \"" + own_path + L"\"") != ERROR_ALREADY_EXISTS) {
        std::fprintf(stderr, "[FAIL] Launcher did not recognize the already running test process\n");
        ok = false;
    }
    const std::filesystem::path target = LR"(i:\1-gta6xbox\GTA6\game_scarlett_master.exe)";
    std::error_code ec;
    if (std::filesystem::exists(target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --inspect \"" + target.wstring() + L"\"";
        const int rc = RunProcessAndWait(cmd);
        if (rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --inspect returned %d\n", rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --inspect resolved 100%% of game_scarlett_master.exe imports\n");
        }
    }

    const int bad_rc = RunProcessAndWait(L"\"" + launcher.wstring() + L"\" --inspect \"nonexistent_dummy.exe\"");
    if (bad_rc == 0) {
        std::fprintf(stderr, "[FAIL] xsx_launcher --inspect unexpectedly succeeded on nonexistent file\n");
        ok = false;
    } else {
        std::printf("[PASS] xsx_launcher --inspect negative test returned exit=%d\n", bad_rc);
    }

    // Verify PKT-02 & PKT-03 alias DLLs exist and run unit targets under --run-controlled
    if (!std::filesystem::exists(bin_dir / L"xsx_bvh.dll", ec) ||
        !std::filesystem::exists(bin_dir / L"xsx_ffx.dll", ec) ||
        !std::filesystem::exists(bin_dir / L"xsx_http.dll", ec) ||
        !std::filesystem::exists(bin_dir / L"xsx_whp.dll", ec) ||
        !std::filesystem::exists(bin_dir / L"xsx_ws.dll", ec)) {
        std::fprintf(stderr, "[FAIL] Missing short-named alias DLLs in bin/\n");
        ok = false;
    } else {
        std::printf("[PASS] Middleware & network guard DLLs (xsx_bvh, xsx_ffx, xsx_http, xsx_whp, xsx_ws) present\n");
    }

    const std::filesystem::path xgr_target = bin_dir / L"xsx_xgr_test_target.exe";
    if (std::filesystem::exists(xgr_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 xgr_target.wstring() + L"\" --timeout-ms 15000";
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_xgr_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_xgr_test_target (live network guards) passed (0)\n");
        }
    }

    const std::filesystem::path xcrd_target = bin_dir / L"xsx_xcrdapi_test_target.exe";
    if (std::filesystem::exists(xcrd_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 xcrd_target.wstring() + L"\" --timeout-ms 15000";
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_xcrdapi_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_xcrdapi_test_target (DirectStorage + XMem DMA) passed (0)\n");
        }
    }

    const std::filesystem::path d3d_target = bin_dir / L"xsx_d3d12_xs_test_target.exe";
    if (std::filesystem::exists(d3d_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 d3d_target.wstring() + L"\" --timeout-ms 900000"; // PKT-27..34 device tests run minutes
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_d3d12_xs_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_d3d12_xs_test_target (D3D12XS + Compute Untile) passed (0)\n");
        }
    }

    const std::filesystem::path shader_target = bin_dir / L"xsx_shader_test_target.exe";
    if (std::filesystem::exists(shader_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 shader_target.wstring() + L"\" --timeout-ms 2700000"; // GPU oracles, world-corpus walker and mesh compiles
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_shader_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_shader_test_target (RDNA2 -> DXIL GPU + Cache) passed (0)\n");
        }
    }

    const std::filesystem::path mw_target = bin_dir / L"xsx_middleware_test_target.exe";
    if (std::filesystem::exists(mw_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 mw_target.wstring() + L"\" --timeout-ms 25000";
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_middleware_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_middleware_test_target (DXR BVH + FSR + VRS/Mesh/SF) passed (0)\n");
        }
    }

    const std::filesystem::path audio_target = bin_dir / L"xsx_audio_input_test_target.exe";
    if (std::filesystem::exists(audio_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 audio_target.wstring() + L"\" --timeout-ms 15000";
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_audio_input_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_audio_input_test_target (Audio + GameInput COM) passed (0)\n");
        }
    }

    const std::filesystem::path vfs_target = bin_dir / L"xsx_vfs_test_target.exe";
    if (std::filesystem::exists(vfs_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 vfs_target.wstring() + L"\" --timeout-ms 15000";
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_vfs_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_vfs_test_target (VFS Write-Guard) passed (0)\n");
        }
    }

    const std::filesystem::path xmem_target = bin_dir / L"xsx_xmem_test_target.exe";
    if (std::filesystem::exists(xmem_target, ec)) {
        const std::wstring cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                 xmem_target.wstring() + L"\" --timeout-ms 10000";
        const int run_rc = RunProcessAndWait(cmd);
        if (run_rc != 0) {
            std::fprintf(stderr, "[FAIL] xsx_launcher --run-controlled xsx_xmem_test_target returned %d\n", run_rc);
            ok = false;
        } else {
            std::printf("[PASS] xsx_launcher --run-controlled xsx_xmem_test_target exited cleanly (0)\n");
        }

        // Real colliding-DLL in-RAM override test inside build/bin/collision_test/
        const auto col_dir = bin_dir / L"collision_test";
        std::filesystem::create_directories(col_dir, ec);
        const auto col_exe = col_dir / L"xsx_xmem_test_target.exe";
        std::filesystem::copy_file(xmem_target, col_exe, std::filesystem::copy_options::overwrite_existing, ec);
        // Place a 0-byte dummy colliding XboxBvhBuilder.dll in col_dir
        {
            HANDLE h = CreateFileW((col_dir / L"XboxBvhBuilder.dll").c_str(), GENERIC_WRITE, 0, nullptr,
                                   CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        const std::wstring col_cmd = L"\"" + launcher.wstring() + L"\" --run-controlled \"" +
                                     col_exe.wstring() + L"\" --timeout-ms 10000";
        const int col_rc = RunProcessAndWait(col_cmd);
        std::filesystem::remove_all(col_dir, ec);
        if (col_rc != 0) {
            std::fprintf(stderr, "[FAIL] Colliding-DLL in-RAM override test returned %d\n", col_rc);
            ok = false;
        } else {
            std::printf("[PASS] Colliding-DLL in-RAM import override (XboxBvhBuilder.dll -> xsx_bvh.dll) passed\n");
        }
    }

    return ok ? 0 : 1;
}
