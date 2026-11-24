#include "loader/live_runner.h"
#include "common/logger.h"

#include <windows.h>
#include <dbghelp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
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

struct LoadedModuleInfo {
    std::uintptr_t base = 0;
    std::size_t size = 0;
    std::string name;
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

void UpsertEnvEntry(std::vector<std::wstring>& entries,
                    const std::wstring& key,
                    const std::wstring& value) {
    const std::wstring prefix = key + L"=";
    for (auto& e : entries) {
        if (e.size() >= prefix.size() && _wcsnicmp(e.c_str(), prefix.c_str(), prefix.size()) == 0) {
            e = prefix + value;
            return;
        }
    }
    entries.push_back(prefix + value);
}

std::vector<wchar_t> BuildChildEnvironment(const std::filesystem::path& bin_dir,
                                           const std::filesystem::path& exe_dir,
                                           const std::filesystem::path& log_file) {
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

    if (!log_file.empty()) {
        UpsertEnvEntry(entries, L"XSX_LOG_FILE", log_file.wstring());
    }

    if (_wcsicmp(exe_dir.c_str(), bin_dir.c_str()) != 0) {
        const auto sandbox_dir = bin_dir.parent_path() / L"sandbox";
        UpsertEnvEntry(entries, L"XSX_PROTECTED_DIR", exe_dir.wstring());
        UpsertEnvEntry(entries, L"XSX_SHIM_DIR", bin_dir.wstring());
        UpsertEnvEntry(entries, L"XSX_SANDBOX_DIR", sandbox_dir.wstring());
        UpsertEnvEntry(entries, L"XSX_AUTO_BIND_HWND", L"1");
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
    DWORD old_prot = 0;
    const std::size_t bytes = replacement.size() + 1;
    if (!VirtualProtectEx(proc, reinterpret_cast<LPVOID>(addr), bytes, PAGE_READWRITE, &old_prot)) {
        return false;
    }
    SIZE_T written = 0;
    const BOOL ok = WriteProcessMemory(proc, reinterpret_cast<LPVOID>(addr), replacement.c_str(), bytes, &written);
    DWORD dummy = 0;
    VirtualProtectEx(proc, reinterpret_cast<LPVOID>(addr), bytes, old_prot, &dummy);
    return ok && written == bytes;
}

void ApplyInRamImportOverrides(HANDLE proc,
                               const std::filesystem::path& game_dir,
                               const std::filesystem::path& bin_dir) {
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

std::size_t ReadRemoteImageSize(HANDLE proc, std::uintptr_t base) noexcept {
    if (!base) return 0u;
    IMAGE_DOS_HEADER dos{};
    SIZE_T got = 0;
    if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(base), &dos, sizeof(dos), &got) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE) {
        return 0x10000u;
    }
    IMAGE_NT_HEADERS64 nt{};
    if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(base + dos.e_lfanew), &nt, sizeof(nt), &got) ||
        nt.Signature != IMAGE_NT_SIGNATURE) {
        return 0x10000u;
    }
    return nt.OptionalHeader.SizeOfImage;
}

std::string FormatRemoteAddress(const std::vector<LoadedModuleInfo>& mods, std::uintptr_t addr) {
    char buf[160]{};
    for (const auto& m : mods) {
        if (addr >= m.base && addr < m.base + m.size) {
            std::snprintf(buf, sizeof(buf), "%s+0x%llX (0x%016llX)",
                          m.name.c_str(),
                          static_cast<unsigned long long>(addr - m.base),
                          static_cast<unsigned long long>(addr));
            return std::string(buf);
        }
    }
    std::snprintf(buf, sizeof(buf), "0x%016llX", static_cast<unsigned long long>(addr));
    return std::string(buf);
}

void DumpThreadDiagnostics(HANDLE proc,
                           DWORD tid,
                           std::uintptr_t exc_addr,
                           DWORD code,
                           DWORD first_chance,
                           const std::vector<LoadedModuleInfo>& mods) {
    char hdr[256]{};
    std::snprintf(hdr, sizeof(hdr),
                  "Exception 0x%08lX (first_chance=%lu, T%lu) at %s",
                  code, first_chance, tid, FormatRemoteAddress(mods, exc_addr).c_str());
    XSX_LOG_ERROR("LIVE", hdr);

    HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!th) return;

    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_ALL;
    if (GetThreadContext(th, &ctx)) {
        char reg1[256]{}, reg2[256]{};
        std::snprintf(reg1, sizeof(reg1),
                      "Regs RAX=0x%llX RBX=0x%llX RCX=0x%llX RDX=0x%llX RSI=0x%llX RDI=0x%llX",
                      ctx.Rax, ctx.Rbx, ctx.Rcx, ctx.Rdx, ctx.Rsi, ctx.Rdi);
        std::snprintf(reg2, sizeof(reg2),
                      "Regs RSP=0x%llX RBP=0x%llX R8=0x%llX R9=0x%llX R10=0x%llX RIP=0x%llX",
                      ctx.Rsp, ctx.Rbp, ctx.R8, ctx.R9, ctx.R10, ctx.Rip);
        XSX_LOG_ERROR("LIVE", reg1);
        XSX_LOG_ERROR("LIVE", reg2);

        unsigned char code_bytes[16]{};
        SIZE_T got = 0;
        if (ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(ctx.Rip), code_bytes, sizeof(code_bytes), &got) && got > 0) {
            std::string hex = "Code[RIP]:";
            for (SIZE_T i = 0; i < got; ++i) {
                char b[8]{};
                std::snprintf(b, sizeof(b), " %02X", code_bytes[i]);
                hex += b;
            }
            XSX_LOG_ERROR("LIVE", hex);
        }

        std::uint64_t stk[8]{};
        if (ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(ctx.Rsp), stk, sizeof(stk), &got) && got >= 8) {
            const std::size_t n = got / sizeof(std::uint64_t);
            std::string trace = "Stack[RSP]:";
            for (std::size_t i = 0; i < n; ++i) {
                if (stk[i] == 0) continue;
                trace += " [" + std::to_string(i * 8) + "]=" +
                         FormatRemoteAddress(mods, static_cast<std::uintptr_t>(stk[i]));
            }
            XSX_LOG_ERROR("LIVE", trace);
        }
    }
    CloseHandle(th);
}

} // namespace

namespace {

// Symbolisierter Stack-Scan des aktuell (im Debug-Event) angehaltenen Threads.
void DumpSymbolizedStackScan(HANDLE proc, DWORD tid, const std::vector<LoadedModuleInfo>& mods, const char* reason) {
    static bool sym_ready = false;
    if (!sym_ready) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
        sym_ready = SymInitializeW(proc, nullptr, TRUE) != FALSE;
    } else {
        SymRefreshModuleList(proc);
    }
    HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!th) return;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    if (!GetThreadContext(th, &ctx)) {
        CloseHandle(th);
        return;
    }
    XSX_LOG_ERROR("LIVE", std::string("Stack walk (") + reason + ") T" + std::to_string(tid));
    if (sym_ready) {
        CONTEXT wctx = ctx;
        STACKFRAME64 sf{};
        sf.AddrPC.Offset = wctx.Rip;
        sf.AddrPC.Mode = AddrModeFlat;
        sf.AddrFrame.Offset = wctx.Rbp;
        sf.AddrFrame.Mode = AddrModeFlat;
        sf.AddrStack.Offset = wctx.Rsp;
        sf.AddrStack.Mode = AddrModeFlat;
        for (int f = 0; f < 32; ++f) {
            if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, th, &sf, &wctx, nullptr,
                             SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
                sf.AddrPC.Offset == 0) {
                break;
            }
            const auto a = static_cast<std::uintptr_t>(sf.AddrPC.Offset);
            alignas(SYMBOL_INFOW) unsigned char sbuf2[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)]{};
            auto* si2 = reinterpret_cast<SYMBOL_INFOW*>(sbuf2);
            si2->SizeOfStruct = sizeof(SYMBOL_INFOW);
            si2->MaxNameLen = 255;
            DWORD64 disp2 = 0;
            std::string sym2;
            if (SymFromAddrW(proc, static_cast<DWORD64>(a), &disp2, si2)) {
                char nb[300]{};
                WideCharToMultiByte(CP_UTF8, 0, si2->Name, -1, nb, sizeof(nb), nullptr, nullptr);
                char h[32]{};
                std::snprintf(h, sizeof(h), "+0x%llX", static_cast<unsigned long long>(disp2));
                sym2 = std::string(" ") + nb + h;
            }
            XSX_LOG_ERROR("LIVE", "  #" + std::to_string(f) + " " + FormatRemoteAddress(mods, a) + sym2);
        }
    }
    CloseHandle(th);
    XSX_LOG_ERROR("LIVE", std::string("Stack scan (") + reason + ") T" + std::to_string(tid));
    constexpr std::size_t kSlots = 2048u;
    std::vector<std::uint64_t> stk(kSlots, 0u);
    std::size_t n = 0u;
    while (n < kSlots) {
        const std::uintptr_t cur = static_cast<std::uintptr_t>(ctx.Rsp) + n * sizeof(std::uint64_t);
        const std::size_t to_page_end = 0x1000u - (cur & 0xFFFu);
        const std::size_t chunk = (std::min)(to_page_end / sizeof(std::uint64_t), kSlots - n);
        SIZE_T got = 0;
        if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(cur), stk.data() + n, chunk * sizeof(std::uint64_t), &got) ||
            got == 0) {
            break;
        }
        n += got / sizeof(std::uint64_t);
    }
    int printed = 0;
    for (std::size_t i = 0; i < n && printed < 48; ++i) {
        const std::uintptr_t a = static_cast<std::uintptr_t>(stk[i]);
        bool in_mod = false;
        for (const auto& m : mods) {
            if (a >= m.base && a < m.base + m.size) {
                in_mod = true;
                break;
            }
        }
        if (!in_mod) continue;
        alignas(SYMBOL_INFOW) unsigned char sbuf[sizeof(SYMBOL_INFOW) + 256 * sizeof(wchar_t)]{};
        auto* si = reinterpret_cast<SYMBOL_INFOW*>(sbuf);
        si->SizeOfStruct = sizeof(SYMBOL_INFOW);
        si->MaxNameLen = 255;
        DWORD64 disp = 0;
        std::string sym;
        if (sym_ready && SymFromAddrW(proc, static_cast<DWORD64>(a), &disp, si)) {
            char nb[300]{};
            WideCharToMultiByte(CP_UTF8, 0, si->Name, -1, nb, sizeof(nb), nullptr, nullptr);
            sym = std::string(" ") + nb + "+0x" + [&] { char h[24]{}; std::snprintf(h, sizeof(h), "%llX", static_cast<unsigned long long>(disp)); return std::string(h); }();
        }
        XSX_LOG_ERROR("LIVE", "  [rsp+" + std::to_string(i * 8) + "] " + FormatRemoteAddress(mods, a) + sym);
        ++printed;
    }
}

} // namespace

int RunControlled(const std::filesystem::path& exe_path,
                  std::uint32_t timeout_ms,
                  const std::filesystem::path& log_file) {
    std::error_code ec;
    if (!std::filesystem::exists(exe_path, ec)) {
        XSX_LOG_ERROR("LIVE", "Executable does not exist: " + exe_path.string());
        return 2;
    }

    const auto bin_dir = GetLauncherBinDir();
    const auto exe_dir = exe_path.parent_path();
    auto env_block = BuildChildEnvironment(bin_dir, exe_dir, log_file);
    const std::wstring app_path = exe_path.wstring();
    const std::wstring work_dir = exe_dir.wstring();

    const UINT prev_err_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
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
    SetErrorMode(prev_err_mode);

    if (!created) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "CreateProcessW failed err=%lu", GetLastError());
        XSX_LOG_ERROR("LIVE", msg);
        return 2;
    }

    ApplyInRamImportOverrides(pi.hProcess, exe_dir, bin_dir);
    ResumeThread(pi.hThread);

    const auto start_time = std::chrono::steady_clock::now();
    bool running = true;
    bool seen_initial_bp = false;
    bool timed_out = false;
    int exit_code = 1;
    std::vector<LoadedModuleInfo> mods;
    constexpr std::size_t kMaxSoftAssertSkips = 4096u;
    std::size_t soft_assert_skips = 0u;
    std::unordered_map<std::uintptr_t, std::uint32_t> soft_assert_hits;
    int av_stack_scans = 0;
    std::uint64_t clzero_passes = 0u;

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
            case CREATE_PROCESS_DEBUG_EVENT: {
                if (ev.u.CreateProcessInfo.hFile) {
                    CloseHandle(ev.u.CreateProcessInfo.hFile);
                }
                const auto base = reinterpret_cast<std::uintptr_t>(ev.u.CreateProcessInfo.lpBaseOfImage);
                mods.push_back(LoadedModuleInfo{
                    base, ReadRemoteImageSize(pi.hProcess, base), exe_path.filename().string()});
                XSX_LOG_INFO("LIVE", "Child process created (" + exe_path.filename().string() + ")");
                break;
            }

            case LOAD_DLL_DEBUG_EVENT: {
                const std::string dll_path = DescribePathFromHandle(ev.u.LoadDll.hFile);
                if (ev.u.LoadDll.hFile) {
                    CloseHandle(ev.u.LoadDll.hFile);
                }
                const auto base = reinterpret_cast<std::uintptr_t>(ev.u.LoadDll.lpBaseOfDll);
                const std::string short_name = std::filesystem::path(dll_path).filename().string();
                mods.push_back(LoadedModuleInfo{base, ReadRemoteImageSize(pi.hProcess, base), short_name});
                XSX_LOG_INFO("LIVE", "Loaded DLL: " + dll_path);
                break;
            }

            case UNLOAD_DLL_DEBUG_EVENT: {
                const auto base = reinterpret_cast<std::uintptr_t>(ev.u.UnloadDll.lpBaseOfDll);
                mods.erase(std::remove_if(mods.begin(), mods.end(),
                                          [base](const LoadedModuleInfo& m) { return m.base == base; }),
                           mods.end());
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
                            if (s.find("Removing Device") != std::string::npos) {
                                DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods, "D3D12 Removing Device");
                            }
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

                // Emulate CLWB (66 0F AE /6) on actual faulting thread
                if (code == EXCEPTION_ILLEGAL_INSTRUCTION) {
                    unsigned char op[4]{};
                    SIZE_T got = 0;
                    // CLZERO (0F 01 FC) wird im Kindprozess per VEH (xmem.dll) emuliert: still weiterreichen.
                    if (ex.dwFirstChance != 0 &&
                        ReadProcessMemory(pi.hProcess, ex.ExceptionRecord.ExceptionAddress, op, 3, &got) && got == 3 &&
                        op[0] == 0x0F && op[1] == 0x01 && op[2] == 0xFC) {
                        if (clzero_passes++ == 0u) {
                            XSX_LOG_WARN("LIVE", "AMD CLZERO detected; delegated to in-process VEH emulation (xmem.dll)");
                        }
                        cont_status = DBG_EXCEPTION_NOT_HANDLED;
                        break;
                    }
                    got = 0;
                    if (ReadProcessMemory(pi.hProcess, ex.ExceptionRecord.ExceptionAddress, op, 4, &got) &&
                        got == 4 && op[0] == 0x66 && op[1] == 0x0F && op[2] == 0xAE && ((op[3] & 0x38u) == 0x30u)) {
                        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, ev.dwThreadId);
                        if (th) {
                            CONTEXT ctx{};
                            ctx.ContextFlags = CONTEXT_CONTROL;
                            if (GetThreadContext(th, &ctx)) {
                                ctx.Rip += 4;
                                SetThreadContext(th, &ctx);
                                cont_status = DBG_CONTINUE;
                                XSX_LOG_WARN("LIVE", "Emulated CLWB in child process");
                                CloseHandle(th);
                                break;
                            }
                            CloseHandle(th);
                        }
                    }
                }

                const auto addr = reinterpret_cast<std::uintptr_t>(ex.ExceptionRecord.ExceptionAddress);

                // RAGE-Soft-Asserts: einzelnes int 3 (0xCC) im Spielmodul, dem kein weiteres
                // 0xCC folgt (kein Padding), wird geloggt und uebersprungen (DEC-035).
                if (code == EXCEPTION_BREAKPOINT && ex.dwFirstChance != 0 && !mods.empty() &&
                    addr >= mods.front().base && addr < mods.front().base + mods.front().size &&
                    soft_assert_skips < kMaxSoftAssertSkips) {
                    unsigned char op[2]{};
                    SIZE_T got = 0;
                    if (ReadProcessMemory(pi.hProcess, ex.ExceptionRecord.ExceptionAddress, op, 2, &got) &&
                        got == 2 && op[0] == 0xCC && op[1] != 0xCC) {
                        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, ev.dwThreadId);
                        if (th) {
                            CONTEXT ctx{};
                            ctx.ContextFlags = CONTEXT_CONTROL;
                            if (GetThreadContext(th, &ctx)) {
                                ctx.Rip = static_cast<DWORD64>(addr + 1u);
                                if (SetThreadContext(th, &ctx)) {
                                    ++soft_assert_skips;
                                    if (++soft_assert_hits[addr] == 1u) {
                                        XSX_LOG_WARN("LIVE", "Skipped RAGE soft assert (int 3) at " +
                                                                 FormatRemoteAddress(mods, addr));
                                    }
                                    cont_status = DBG_CONTINUE;
                                    CloseHandle(th);
                                    break;
                                }
                            }
                            CloseHandle(th);
                        }
                    }
                }

                DumpThreadDiagnostics(pi.hProcess, ev.dwThreadId, addr, code, ex.dwFirstChance, mods);
                if (code == EXCEPTION_ACCESS_VIOLATION && ex.dwFirstChance != 0 && av_stack_scans < 2) {
                    ++av_stack_scans;
                    DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods, "first-chance access violation");
                }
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
