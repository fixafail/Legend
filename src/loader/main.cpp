#include "common/logger.h"
#include "common/pe_inspect.h"
#include "loader/live_runner.h"
#include "loader/veh_handler.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <iostream>
#include <limits>
#include <set>
#include <string>
#include <unordered_map>

namespace {

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

std::filesystem::path GetSelfDirectory() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf).parent_path();
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

struct ExportCacheEntry {
    bool loaded = false;
    std::set<std::string> names;
    std::set<std::uint16_t> ordinals;
};

class SymbolResolver {
public:
    SymbolResolver(std::filesystem::path shim_dir, std::filesystem::path game_dir)
        : shim_dir_(std::move(shim_dir)), game_dir_(std::move(game_dir)) {}

    bool ResolveModule(const xsx::pe::ImportModule& mod,
                       std::string& origin_out,
                       std::vector<std::string>& missing_symbols_out) {
        const std::string lower = ToLowerAscii(mod.dll_name);
        const std::filesystem::path shim_candidate = shim_dir_ / mod.dll_name;
        const std::filesystem::path game_candidate = game_dir_ / mod.dll_name;

        // 1. Prioritize our own built shim/replacement DLLs (read-only PE export parsing, no execution)
        std::error_code ec;
        if (std::filesystem::exists(shim_candidate, ec)) {
            origin_out = "SHIM (" + shim_candidate.string() + ")";
            return CheckPeExports(shim_candidate, mod, missing_symbols_out);
        }

        // 2. Check target game directory (read-only PE export parsing; never executes foreign DllMain!)
        if (!game_dir_.empty() && std::filesystem::exists(game_candidate, ec)) {
            origin_out = "GAME (" + game_candidate.string() + ")";
            return CheckPeExports(game_candidate, mod, missing_symbols_out);
        }

        // 3. Fallback to Windows System32 / ApiSet schema (only OS-provided DLLs)
        const std::wstring wdll = Utf8ToWide(mod.dll_name);
        HMODULE hmod = GetModuleHandleW(wdll.c_str());
        bool must_free = false;
        if (!hmod) {
            hmod = LoadLibraryExW(wdll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!hmod) {
                // API-sets (api-ms-win-*, ext-ms-win-*) resolve cleanly via standard LoadLibraryW
                hmod = LoadLibraryW(wdll.c_str());
            }
            must_free = (hmod != nullptr);
        }

        if (!hmod) {
            origin_out = "MISSING_DLL";
            for (const auto& sym : mod.symbols) {
                missing_symbols_out.push_back(sym.is_ordinal
                    ? ("#" + std::to_string(sym.ordinal))
                    : sym.name);
            }
            return false;
        }

        origin_out = "WINDOWS_OS (" + lower + ")";
        bool all_ok = true;
        for (const auto& sym : mod.symbols) {
            FARPROC p = nullptr;
            if (sym.is_ordinal) {
                p = GetProcAddress(hmod, reinterpret_cast<LPCSTR>(static_cast<ULONG_PTR>(sym.ordinal)));
            } else {
                p = GetProcAddress(hmod, sym.name.c_str());
            }
            if (!p) {
                all_ok = false;
                missing_symbols_out.push_back(sym.is_ordinal
                    ? ("#" + std::to_string(sym.ordinal))
                    : sym.name);
            }
        }
        if (must_free) {
            FreeLibrary(hmod);
        }
        return all_ok;
    }

private:
    bool CheckPeExports(const std::filesystem::path& dll_path,
                        const xsx::pe::ImportModule& mod,
                        std::vector<std::string>& missing_symbols_out) {
        const std::string key = ToLowerAscii(dll_path.string());
        auto& cache = export_cache_[key];
        if (!cache.loaded) {
            cache.loaded = true;
            const auto exp = xsx::pe::InspectExports(dll_path);
            if (exp.valid) {
                for (const auto& e : exp.entries) {
                    cache.ordinals.insert(e.ordinal);
                    if (!e.name.empty()) {
                        cache.names.insert(e.name);
                    }
                }
            }
        }

        bool all_ok = true;
        for (const auto& sym : mod.symbols) {
            bool found = false;
            if (sym.is_ordinal) {
                found = cache.ordinals.contains(sym.ordinal);
            } else {
                found = cache.names.contains(sym.name);
            }
            if (!found) {
                all_ok = false;
                missing_symbols_out.push_back(sym.is_ordinal
                    ? ("#" + std::to_string(sym.ordinal))
                    : sym.name);
            }
        }
        return all_ok;
    }

    std::filesystem::path shim_dir_;
    std::filesystem::path game_dir_;
    std::unordered_map<std::string, ExportCacheEntry> export_cache_;
};

int RunInspect(const std::filesystem::path& target_exe) {
    XSX_LOG_INFO("LAUNCHER", "Inspecting PE32+ executable (read-only): " + target_exe.string());
    const auto info = xsx::pe::InspectExecutable(target_exe);
    if (!info.valid) {
        XSX_LOG_ERROR("LAUNCHER", "PE inspection failed: " + info.error);
        return 2;
    }

    std::printf("Target: %s\n", target_exe.string().c_str());
    std::printf("  FileSize: %llu bytes | Machine: 0x%04X | Subsystem: %u | EntryRVA: 0x%08X\n",
                static_cast<unsigned long long>(info.file_size),
                info.machine,
                info.subsystem,
                info.entry_point_rva);
    std::printf("  Sections (%zu):\n", info.sections.size());
    for (const auto& sec : info.sections) {
        std::printf("    %-8s RVA=0x%08X VSize=0x%08X Raw=0x%08X Chars=0x%08X\n",
                    sec.name.c_str(), sec.virtual_address, sec.virtual_size,
                    sec.raw_size, sec.characteristics);
    }

    SymbolResolver resolver(GetSelfDirectory(), target_exe.parent_path());
    std::size_t missing_dlls = 0;
    std::size_t missing_syms = 0;
    std::size_t total_syms = 0;
    std::size_t total_modules = 0;

    std::deque<std::filesystem::path> queue;
    std::set<std::string> visited;
    visited.insert(ToLowerAscii(target_exe.string()));

    auto inspect_imports = [&](const std::vector<xsx::pe::ImportModule>& imports, bool print_modules) {
        for (const auto& mod : imports) {
            ++total_modules;
            total_syms += mod.symbols.size();
            std::string origin;
            std::vector<std::string> missing;
            const bool ok = resolver.ResolveModule(mod, origin, missing);
            if (origin == "MISSING_DLL") {
                ++missing_dlls;
            }
            missing_syms += missing.size();

            if (origin.rfind("GAME (", 0) == 0) {
                const auto game_dll = target_exe.parent_path() / mod.dll_name;
                const std::string key = ToLowerAscii(game_dll.string());
                if (visited.insert(key).second) {
                    queue.push_back(game_dll);
                }
            }

            if (print_modules) {
                std::printf("    [%s] %-42s (%zu syms) -> %s\n",
                            ok ? "OK  " : "MISS",
                            mod.dll_name.c_str(),
                            mod.symbols.size(),
                            origin.c_str());
            }
            for (const auto& m : missing) {
                std::printf("        MISSING in %s: %s\n", mod.dll_name.c_str(), m.c_str());
            }
        }
    };

    std::printf("  Direct Imports (%zu modules):\n", info.imports.size());
    inspect_imports(info.imports, true);

    std::size_t transitive_files = 0;
    while (!queue.empty()) {
        const auto dep = queue.front();
        queue.pop_front();
        const auto dep_info = xsx::pe::InspectExecutable(dep);
        if (!dep_info.valid) {
            ++missing_dlls;
            std::printf("  [MISS] Transitive GAME DLL parse failed: %s (%s)\n",
                        dep.string().c_str(), dep_info.error.c_str());
            continue;
        }
        ++transitive_files;
        std::printf("  Transitive GAME DLL: %s (%zu modules)\n",
                    dep.filename().string().c_str(), dep_info.imports.size());
        inspect_imports(dep_info.imports, false);
    }

    std::printf("Summary: %zu module edges (+%zu transitive GAME DLLs), %zu symbols | missing_dlls=%zu, missing_symbols=%zu\n",
                total_modules, transitive_files, total_syms, missing_dlls, missing_syms);
    return (missing_dlls == 0 && missing_syms == 0) ? 0 : 1;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    xsx::veh::InstallVectoredExceptionHandler();

    int exit_code = 0;
    std::filesystem::path log_file;
    std::vector<std::wstring_view> positional;
    for (int i = 1; i < argc; ++i) {
        const std::wstring_view arg(argv[i]);
        if (arg == L"--log-file" && i + 1 < argc) {
            log_file = std::filesystem::path(argv[++i]);
        } else {
            positional.push_back(arg);
        }
    }
    if (!log_file.empty()) {
        std::error_code ec;
        const auto abs_log = std::filesystem::weakly_canonical(log_file, ec);
        if (!ec) log_file = abs_log;
        xsx::SetLogFilePath(log_file.wstring());
    }

    if (positional.size() >= 2 && positional[0] == L"--inspect") {
        exit_code = RunInspect(std::filesystem::path(positional[1]));
    } else if (positional.size() >= 2 && positional[0] == L"--run-controlled") {
        std::error_code path_error;
        auto target_exe = std::filesystem::absolute(std::filesystem::path(positional[1]), path_error);
        if (!path_error) target_exe = std::filesystem::weakly_canonical(target_exe, path_error);
        if (path_error || target_exe.empty()) {
            std::fwprintf(stderr, L"Invalid executable path.\n");
            return 2;
        }
        const auto self_dir = GetSelfDirectory();
        const bool external_title = _wcsicmp(target_exe.parent_path().c_str(), self_dir.c_str()) != 0;
        if (log_file.empty()) {
            wchar_t env_log[MAX_PATH * 4]{};
            const DWORD env_n = GetEnvironmentVariableW(L"XSX_LOG_FILE", env_log, static_cast<DWORD>(std::size(env_log)));
            if (env_n > 0u && env_n < std::size(env_log)) {
                log_file = std::filesystem::path(std::wstring(env_log, env_n));
                xsx::SetLogFilePath(log_file.wstring());
            } else {
                if (external_title) {
                    log_file = self_dir.parent_path() / L"sandbox" / L"logs" / L"xsx_runtime.log";
                    xsx::SetLogFilePath(log_file.wstring());
                }
            }
        }
        std::uint32_t timeout_ms = external_title ? 0u : 10000u;
        if (positional.size() != 2) {
            if (positional.size() != 4 || positional[2] != L"--timeout-ms" || positional[3].empty()) {
                std::fwprintf(stderr, L"Expected --timeout-ms <milliseconds>.\n");
                return 2;
            }
            timeout_ms = 0u;
            for (const wchar_t c : positional[3]) {
                if (c < L'0' || c > L'9' ||
                    timeout_ms > ((std::numeric_limits<std::uint32_t>::max)() - (c - L'0')) / 10u) {
                    std::fwprintf(stderr, L"Invalid timeout in milliseconds.\n");
                    return 2;
                }
                timeout_ms = timeout_ms * 10u + static_cast<std::uint32_t>(c - L'0');
            }
        }
        exit_code = xsx::loader::RunControlled(target_exe, timeout_ms, log_file);
    } else {
        std::wprintf(L"xsx_launcher (PKT-09)\n");
        std::wprintf(L"Usage:\n");
        std::wprintf(L"  xsx_launcher.exe [--log-file <path>] --inspect <path-to-game.exe>\n");
        std::wprintf(L"  xsx_launcher.exe [--log-file <path>] --run-controlled <path-to-exe> [--timeout-ms <ms>]\n");
        std::wprintf(L"  External titles run until exit. Use --timeout-ms for a bounded capture (0 = unlimited).\n");
        exit_code = 1;
    }

    xsx::veh::UninstallVectoredExceptionHandler();
    return exit_code;
}
