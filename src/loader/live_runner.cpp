#include "loader/live_runner.h"
#include "common/logger.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace xsx::loader {

namespace {

struct ProcessBasicInfo {
    PVOID reserved1 = nullptr;
    PVOID peb_base_address = nullptr;
    PVOID reserved2[2]{};
    ULONG_PTR unique_process_id = 0;
    PVOID reserved3 = nullptr;
};

using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::filesystem::path GetLauncherBinDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

std::vector<wchar_t> BuildChildEnvironment(const std::filesystem::path& bin_dir) {
    LPWCH raw_env = GetEnvironmentStringsW();
    std::vector<std::wstring> entries;
    bool path_found = false;

    if (raw_env) {
        const wchar_t* cur = raw_env;
        while (*cur != L'\0') {
            std::wstring entry(cur);
            cur += entry.size() + 1;

            if (entry.size() >= 5 && _wcsnicmp(entry.c_str(), L"PATH=", 5) == 0) {
                entries.push_back(L"PATH=" + bin_dir.wstring() + L";" + entry.substr(5));
                path_found = true;
            } else {
                entries.push_back(std::move(entry));
            }
        }
        FreeEnvironmentStringsW(raw_env);
    }

    if (!path_found) {
        entries.push_back(L"PATH=" + bin_dir.wstring());
    }

    std::vector<wchar_t> block;
    for (const auto& e : entries) {
        block.insert(block.end(), e.begin(), e.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

bool ReadChildCString(HANDLE proc, std::uintptr_t addr, std::string& out, std::size_t max_len = 256) {
    out.clear();
    char buf[256]{};
    const std::size_t to_read = (std::min)(max_len, sizeof(buf));
    SIZE_T got = 0;
    if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(addr), buf, to_read, &got) || got == 0) {
        return false;
    }
    for (std::size_t i = 0; i < got; ++i) {
        if (buf[i] == '\0') {
            out.assign(buf, i);
            return true;
        }
    }
    return false;
}

bool PatchChildStringInRam(HANDLE proc, std::uintptr_t addr, const std::string& replacement) {
    // Only overwrite when replacement (including NUL) fits cleanly in original slot.
    DWORD old_prot = 0;
    const SIZE_T len = replacement.size() + 1;
    if (!VirtualProtectEx(proc, reinterpret_cast<LPVOID>(addr), len, PAGE_READWRITE, &old_prot)) {
        return false;
    }
    SIZE_T written = 0;
    const BOOL ok = WriteProcessMemory(proc, reinterpret_cast<LPVOID>(addr), replacement.c_str(), len, &written);
    DWORD dummy = 0;
    VirtualProtectEx(proc, reinterpret_cast<LPVOID>(addr), len, old_prot, &dummy);
    return ok && written == len;
}

void ApplyInRamImportOverrides(HANDLE proc, const std::filesystem::path& game_dir, const std::filesystem::path& bin_dir) {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    if (!ntdll) return;
    auto pNtQuery = reinterpret_cast<NtQueryInformationProcessFn>(
        GetProcAddress(ntdll, "NtQueryInformationProcess"));
    if (!pNtQuery) return;

    ProcessBasicInfo pbi{};
    ULONG ret_len = 0;
    if (pNtQuery(proc, 0 /*ProcessBasicInformation*/, &pbi, sizeof(pbi), &ret_len) != 0 || !pbi.peb_base_address) {
        XSX_LOG_WARN("LIVE", "NtQueryInformationProcess failed; skipping in-RAM import override");
        return;
    }

    // In 64-bit Windows PEB, ImageBaseAddress is at offset +0x10.
    std::uintptr_t image_base = 0;
    SIZE_T got = 0;
    if (!ReadProcessMemory(proc,
                           reinterpret_cast<const char*>(pbi.peb_base_address) + 0x10,
                           &image_base, sizeof(image_base), &got) ||
        got != sizeof(image_base) || image_base == 0) {
        return;
    }

    IMAGE_DOS_HEADER dos{};
    if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(image_base), &dos, sizeof(dos), &got) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return;
    }

    IMAGE_NT_HEADERS64 nt{};
    if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(image_base + dos.e_lfanew), &nt, sizeof(nt), &got) ||
        nt.Signature != IMAGE_NT_SIGNATURE ||
        nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return;
    }

    const auto& imp_dir = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress == 0 || imp_dir.Size == 0) {
        return;
    }

    struct OverrideRule {
        const char* orig_lower;
        const char* alias_name;
        bool always_override;
    };
    constexpr OverrideRule kRules[] = {
        {"xboxbvhbuilder.dll",             "xsx_bvh.dll",  true},
        {"amd_fidelityfx_loader_xbox.dll", "xsx_ffx.dll",  true},
        {"amd_fidelityfx_upscaler_xbox.dll","xsx_ffx.dll", true},
        {"libhttpclient.gdk.dll",          "xsx_http.dll", true},
        {"winhttp.dll",                    "xsx_whp.dll",  true},
        {"ws2_32.dll",                     "xsx_ws.dll",   true},
    };

    const std::uintptr_t imp_va = image_base + imp_dir.VirtualAddress;
    for (std::size_t i = 0; i < 4096; ++i) {
        IMAGE_IMPORT_DESCRIPTOR desc{};
        if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(imp_va + i * sizeof(desc)), &desc, sizeof(desc), &got) ||
            got != sizeof(desc)) {
            break;
        }
        if (desc.Name == 0 && desc.FirstThunk == 0 && desc.OriginalFirstThunk == 0) {
            break;
        }
        const std::uintptr_t name_va = image_base + desc.Name;
        std::string dll_name;
        if (!ReadChildCString(proc, name_va, dll_name)) {
            continue;
        }
        const std::string lower = ToLowerAscii(dll_name);
        for (const auto& rule : kRules) {
            if (lower == rule.orig_lower) {
                std::error_code ec;
                const bool has_alias = std::filesystem::exists(bin_dir / rule.alias_name, ec);
                const bool need_override = rule.always_override || std::filesystem::exists(game_dir / dll_name, ec);
                if (has_alias && need_override && std::strlen(rule.alias_name) <= dll_name.size()) {
                    if (PatchChildStringInRam(proc, name_va, rule.alias_name)) {
                        XSX_LOG_INFO("LIVE", std::string("In-RAM import override: ") + dll_name + " -> " + rule.alias_name);
                    } else {
                        XSX_LOG_WARN("LIVE", std::string("Failed in-RAM import override for ") + dll_name);
                    }
                }
            }
        }
    }
}

std::string DescribePathFromHandle(HANDLE hfile) {
    if (!hfile) return "<unknown>";
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD n = GetFinalPathNameByHandleW(hfile, buf, static_cast<DWORD>(std::size(buf)), FILE_NAME_NORMALIZED);
    if (n == 0 || n >= std::size(buf)) {
        return "<unknown>";
    }
    int bytes = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return "<unknown>";
    std::string utf8(static_cast<std::size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), utf8.data(), bytes, nullptr, nullptr);
    return utf8;
}

} // namespace

int RunControlled(const std::filesystem::path& exe_path, std::uint32_t timeout_ms) {
    std::error_code ec;
    if (!std::filesystem::exists(exe_path, ec)) {
        XSX_LOG_ERROR("LIVE", "Executable does not exist: " + exe_path.string());
        return 2;
    }

    const auto bin_dir = GetLauncherBinDir();
    auto env_block = BuildChildEnvironment(bin_dir);
    const std::wstring app_path = exe_path.wstring();
    const std::wstring work_dir = exe_path.parent_path().wstring();

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    XSX_LOG_INFO("LIVE", "Launching controlled process: " + exe_path.string());
    const BOOL created = CreateProcessW(
        app_path.c_str(),
        nullptr,
        nullptr,
        nullptr,
        FALSE,
        DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT,
        env_block.data(),
        work_dir.empty() ? nullptr : work_dir.c_str(),
        &si,
        &pi);

    if (!created) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "CreateProcessW failed err=%lu", GetLastError());
        XSX_LOG_ERROR("LIVE", msg);
        return 2;
    }

    ApplyInRamImportOverrides(pi.hProcess, exe_path.parent_path(), bin_dir);
    ResumeThread(pi.hThread);

    const auto start_time = std::chrono::steady_clock::now();
    bool running = true;
    bool seen_initial_bp = false;
    bool timed_out = false;
    int exit_code = 1;

    while (running) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time).count();
        if (timeout_ms > 0 && elapsed >= static_cast<long long>(timeout_ms)) {
            timed_out = true;
            XSX_LOG_WARN("LIVE", "Controlled execution timeout reached; terminating child process");
            TerminateProcess(pi.hProcess, 124);
            break;
        }

        DEBUG_EVENT ev{};
        if (!WaitForDebugEvent(&ev, 100)) {
            const DWORD err = GetLastError();
            if (err == ERROR_SEM_TIMEOUT) {
                continue;
            }
            break;
        }

        DWORD cont_status = DBG_CONTINUE;
        switch (ev.dwDebugEventCode) {
            case CREATE_PROCESS_DEBUG_EVENT:
                if (ev.u.CreateProcessInfo.hFile) {
                    CloseHandle(ev.u.CreateProcessInfo.hFile);
                }
                XSX_LOG_INFO("LIVE", "Child process created");
                break;

            case LOAD_DLL_DEBUG_EVENT: {
                const std::string dll_path = DescribePathFromHandle(ev.u.LoadDll.hFile);
                if (ev.u.LoadDll.hFile) {
                    CloseHandle(ev.u.LoadDll.hFile);
                }
                XSX_LOG_INFO("LIVE", "Loaded DLL: " + dll_path);
                break;
            }

            case OUTPUT_DEBUG_STRING_EVENT: {
                const auto& ods = ev.u.DebugString;
                if (ods.lpDebugStringData && ods.nDebugStringLength > 0 && ods.nDebugStringLength < 2048) {
                    if (!ods.fUnicode) {
                        std::string s(ods.nDebugStringLength, '\0');
                        SIZE_T got = 0;
                        if (ReadProcessMemory(pi.hProcess, ods.lpDebugStringData, s.data(), s.size(), &got)) {
                            s.resize(strnlen(s.data(), got));
                            XSX_LOG_INFO("CHILD_DBG", s);
                        }
                    } else {
                        std::wstring ws(ods.nDebugStringLength, L'\0');
                        SIZE_T got = 0;
                        if (ReadProcessMemory(pi.hProcess, ods.lpDebugStringData, ws.data(),
                                              ws.size() * sizeof(wchar_t), &got)) {
                            const int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(),
                                                              static_cast<int>(got / sizeof(wchar_t)),
                                                              nullptr, 0, nullptr, nullptr);
                            if (n > 0) {
                                std::string s(static_cast<std::size_t>(n), '\0');
                                WideCharToMultiByte(CP_UTF8, 0, ws.data(),
                                                    static_cast<int>(got / sizeof(wchar_t)),
                                                    s.data(), n, nullptr, nullptr);
                                XSX_LOG_INFO("CHILD_DBG", s.c_str());
                            }
                        }
                    }
                }
                break;
            }

            case EXCEPTION_DEBUG_EVENT: {
                const auto& ex = ev.u.Exception;
                const DWORD code = ex.ExceptionRecord.ExceptionCode;
                if (code == EXCEPTION_BREAKPOINT && !seen_initial_bp) {
                    seen_initial_bp = true;
                    cont_status = DBG_CONTINUE;
                    break;
                }

                // Emulate CLWB (66 0F AE /6) in remote child if encountered.
                if (code == EXCEPTION_ILLEGAL_INSTRUCTION) {
                    unsigned char op[4]{};
                    SIZE_T got = 0;
                    if (ReadProcessMemory(pi.hProcess, ex.ExceptionRecord.ExceptionAddress, op, 4, &got) &&
                        got == 4 && op[0] == 0x66 && op[1] == 0x0F && op[2] == 0xAE && ((op[3] & 0x38u) == 0x30u)) {
                        CONTEXT ctx{};
                        ctx.ContextFlags = CONTEXT_CONTROL;
                        if (GetThreadContext(pi.hThread, &ctx)) {
                            ctx.Rip += 4;
                            SetThreadContext(pi.hThread, &ctx);
                            cont_status = DBG_CONTINUE;
                            XSX_LOG_WARN("LIVE", "Emulated CLWB in child process");
                            break;
                        }
                    }
                }

                char buf[192]{};
                std::snprintf(buf, sizeof(buf),
                              "Exception 0x%08lX (first_chance=%lu) at addr=0x%016llX",
                              code, ex.dwFirstChance,
                              static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(ex.ExceptionRecord.ExceptionAddress)));
                XSX_LOG_ERROR("LIVE", buf);
                cont_status = DBG_EXCEPTION_NOT_HANDLED;
                break;
            }

            case EXIT_PROCESS_DEBUG_EVENT:
                exit_code = static_cast<int>(ev.u.ExitProcess.dwExitCode);
                running = false;
                break;

            default:
                break;
        }

        ContinueDebugEvent(ev.dwProcessId, ev.dwThreadId, cont_status);
    }

    if (timed_out) {
        exit_code = 124;
    }

    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    char msg[96]{};
    std::snprintf(msg, sizeof(msg), "Controlled process finished with exit_code=%d", exit_code);
    XSX_LOG_INFO("LIVE", msg);
    return exit_code;
}

} // namespace xsx::loader
