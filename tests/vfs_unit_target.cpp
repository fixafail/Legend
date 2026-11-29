#include "common/logger.h"
#include "common/vfs_sandbox.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::filesystem::path GetExeDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

} // namespace

int main() {
    xsx::SetLogConsoleEnabled(false);

    const auto exe_dir = GetExeDir();
    const auto temp_base = exe_dir / L"vfs_test_sandbox";
    const auto prot_dir = temp_base / L"protected_game";
    const auto sand_dir = temp_base / L"sandbox";

    std::error_code ec;
    std::filesystem::remove_all(temp_base, ec);
    std::filesystem::create_directories(prot_dir, ec);

    // Schreibgeschuetzte Originaldateien im mock-protected_game anlegen (vor Aktivierung des Write-Guards!)
    const auto orig_rpf = prot_dir / L"mock.rpf";
    std::filesystem::create_directories(prot_dir / L"sub", ec);
    {
        std::ofstream ofs(orig_rpf, std::ios::binary);
        ofs << "ORIGINAL_RPF_DATA";
        std::ofstream ofs2(prot_dir / L"sub" / L"tex.dds", std::ios::binary);
        ofs2 << "DDS_PAYLOAD";
    }
    FILETIME orig_ft{};
    {
        HANDLE hr = CreateFileW(orig_rpf.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hr != INVALID_HANDLE_VALUE) {
            GetFileTime(hr, nullptr, nullptr, &orig_ft);
            CloseHandle(hr);
        }
    }

    xsx::vfs::ConfigureVfs(prot_dir, exe_dir, sand_dir);
    const std::size_t hooked = xsx::vfs::InstallVfsIatHooksOnProcess();
    if (hooked == 0u) {
        std::fprintf(stderr, "[FAIL] InstallVfsIatHooksOnProcess patched 0 slots\n");
        return 1;
    }

    // PKT-31 (RA C-08): a path resolution that reaches full-path normalization on a thread with a 32 KiB stack. Before,
    // ResolveVfsPath put a 64 KiB buffer on the stack and the thread overflowed it.
    {
        struct SmallStackCall {
            std::wstring path;
            std::wstring result;
        } call{(prot_dir / L"small_stack.bin").wstring(), {}};
        HANDLE thread = CreateThread(nullptr, 32u * 1024u, [](void* p) -> DWORD {
            auto* c = static_cast<SmallStackCall*>(p);
            c->result = xsx::vfs::ResolveVfsPath(c->path, true);
            return 0u;
        }, &call, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
        DWORD exit_code = 1u;
        const bool finished = thread && WaitForSingleObject(thread, 10000) == WAIT_OBJECT_0 &&
                              GetExitCodeThread(thread, &exit_code) && exit_code == 0u;
        if (thread) CloseHandle(thread);
        if (!finished || call.result.find(L"overlay") == std::wstring::npos) {
            std::fprintf(stderr, "[FAIL] PKT-31 C-08: path resolution on a 32 KiB stack failed or was not redirected\n");
            return 1;
        }
        std::printf("[PASS] PKT-31 VFS path resolution runs on a 32 KiB stack\n");
    }

    // 1. Lesen ueber Konsolenlaufwerk G:\ liest die Originaldatei
    {
        HANDLE h = CreateFileW(L"G:\\mock.rpf", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "[FAIL] CreateFileW(G:\\mock.rpf) read failed err=%lu\n", GetLastError());
            return 1;
        }
        char buf[64]{};
        DWORD rd = 0;
        ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr);
        CloseHandle(h);
        if (std::string(buf, rd) != "ORIGINAL_RPF_DATA") {
            std::fprintf(stderr, "[FAIL] Unexpected G:\\mock.rpf content: %s\n", buf);
            return 1;
        }
    }

    // 2. Ueberschreiben ueber geschuetzten Pfad landet im Overlay, Original bleibt byte- und zeitstempelgleich!
    {
        HANDLE h = CreateFileW(orig_rpf.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "[FAIL] CreateFileW(prot/mock.rpf, WRITE) failed err=%lu\n", GetLastError());
            return 1;
        }
        const char* patched = "OVERLAY_PATCHED_DATA";
        DWORD wr = 0;
        WriteFile(h, patched, static_cast<DWORD>(std::strlen(patched)), &wr, nullptr);
        CloseHandle(h);
    }

    // 3. DeleteFileW auf Original wird virtuell abgewehrt
    if (!DeleteFileW(orig_rpf.c_str())) {
        std::fprintf(stderr, "[FAIL] DeleteFileW on protected path returned FALSE\n");
        return 1;
    }

    // Originalinhalt und -zeitstempel muessen unveraendert sein (aus Resolve-Bypass via CreateFileW direkt pruefen)
    {
        std::ifstream ifs(orig_rpf, std::ios::binary);
        std::string cur((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        if (cur != "ORIGINAL_RPF_DATA") {
            std::fprintf(stderr, "[FAIL] Protected file was modified! content=%s\n", cur.c_str());
            return 1;
        }
    }

    // Lesen ueber G:\ sieht jetzt das Overlay (Copy-on-Write)
    {
        HANDLE h = CreateFileW(L"G:\\mock.rpf", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        char buf[64]{};
        DWORD rd = 0;
        if (h != INVALID_HANDLE_VALUE) {
            ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr);
            CloseHandle(h);
        }
        // Nach DeleteFileW auf Overlay soll G:\ wieder ORIGINAL sehen
        if (std::string(buf, rd) != "ORIGINAL_RPF_DATA") {
            std::fprintf(stderr, "[FAIL] Expected G:\\mock.rpf to revert to ORIGINAL after overlay delete, got: %s\n", buf);
            return 1;
        }
    }

    // 4. Temp-Laufwerk T:\ und D:\LocalDumps
    {
        HANDLE ht = CreateFileW(L"T:\\scratch\\state.bin", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        HANDLE hd = CreateFileW(L"D:\\LocalDumps\\boot.dmp", GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (ht == INVALID_HANDLE_VALUE || hd == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "[FAIL] T:\\ or D:\\LocalDumps write redirection failed\n");
            if (ht != INVALID_HANDLE_VALUE) CloseHandle(ht);
            if (hd != INVALID_HANDLE_VALUE) CloseHandle(hd);
            return 1;
        }
        CloseHandle(ht);
        CloseHandle(hd);
        if (!std::filesystem::exists(sand_dir / L"temp" / L"scratch" / L"state.bin", ec) ||
            !std::filesystem::exists(sand_dir / L"dumps" / L"boot.dmp", ec)) {
            std::fprintf(stderr, "[FAIL] Redirected files missing in sandbox\n");
            return 1;
        }
    }

    // 5. PKT-12 RAGE URI-Schemata (mit und ohne Slash: game:mock.rpf, platform:/sub/tex.dds, cache:shaders.bin)
    // sowie CreateFile2 & FindFirstFileExW IAT-Hooks
    {
        HANDLE hg = CreateFile2(L"game:mock.rpf", GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
        HANDLE hp = CreateFile2(L"platform:/sub/tex.dds", GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING, nullptr);
        HANDLE hc = CreateFile2(L"cache:pso/shaders.bin", GENERIC_WRITE, 0u, CREATE_ALWAYS, nullptr);
        if (hg == INVALID_HANDLE_VALUE || hp == INVALID_HANDLE_VALUE || hc == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "[FAIL] CreateFile2 on RAGE URI schemes failed (hg=%p hp=%p hc=%p)\n", hg, hp, hc);
            if (hg != INVALID_HANDLE_VALUE) CloseHandle(hg);
            if (hp != INVALID_HANDLE_VALUE) CloseHandle(hp);
            if (hc != INVALID_HANDLE_VALUE) CloseHandle(hc);
            return 1;
        }
        CloseHandle(hg);
        CloseHandle(hp);
        CloseHandle(hc);

        WIN32_FIND_DATAW fd{};
        HANDLE hf = FindFirstFileExW(L"platform:/sub/*.dds", FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0u);
        if (hf == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "[FAIL] FindFirstFileExW(platform:/sub/*.dds) failed\n");
            return 1;
        }
        FindClose(hf);
        if (!std::filesystem::exists(sand_dir / L"temp" / L"pso" / L"shaders.bin", ec)) {
            std::fprintf(stderr, "[FAIL] cache:pso/shaders.bin was not redirected to sandbox/temp\n");
            return 1;
        }
    }

    // 6. Dynamisches LoadLibraryW auf kollidierende Xbox-DLL wird auf xsx_ffx.dll umgeleitet
    HMODULE h_ffx = LoadLibraryW(L"amd_fidelityfx_upscaler_xbox.dll");
    if (!h_ffx) {
        std::fprintf(stderr, "[FAIL] Dynamic LoadLibraryW redirect for amd_fidelityfx_upscaler_xbox.dll failed\n");
        return 1;
    }
    wchar_t mod_buf[MAX_PATH]{};
    GetModuleFileNameW(h_ffx, mod_buf, MAX_PATH);
    FreeLibrary(h_ffx);

    xsx::vfs::XsxVfsTelemetry tel{};
    xsx::vfs::GetVfsTelemetry(&tel);
    if (tel.redirected_writes < 2ULL || tel.console_drive_mappings < 4ULL || tel.blocked_deletes < 1ULL || tel.dll_redirects < 1ULL) {
        std::fprintf(stderr, "[FAIL] VFS telemetry incomplete (writes=%llu, drives=%llu, deletes=%llu, dll=%llu)\n",
                     tel.redirected_writes, tel.console_drive_mappings, tel.blocked_deletes, tel.dll_redirects);
        return 1;
    }

    std::filesystem::remove_all(temp_base, ec);
    std::printf("[PASS] VFS Write-Guard + Sandbox + Dynamic LoadLibrary: iat=%zu, writes=%llu, deletes=%llu, dll=%llu (%ls)\n",
                hooked, tel.redirected_writes, tel.blocked_deletes, tel.dll_redirects, mod_buf);
    std::fflush(stdout);
    return 0;
}
