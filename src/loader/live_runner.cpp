#include "loader/live_runner.h"
#include "common/capture_checkpoint.h"
#include "common/api_abort.h"
#include "common/build_info.h"
#include "common/logger.h"
#include "common/sse4a.h"
#include "common/telemetry.h"

#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>
#include <winver.h>

#include "xsx_build_info.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cwchar>
#include <iterator>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace xsx::loader {

namespace {

struct CloseWinHandle {
    void operator()(HANDLE handle) const noexcept {
        if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
    }
};
using ScopedHandle = std::unique_ptr<void, CloseWinHandle>;

std::uint64_t RuntimeFileVersion(const std::filesystem::path& path) {
    DWORD ignored{};
    const auto size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!size) return 0;
    std::vector<BYTE> data(size);
    if (!GetFileVersionInfoW(path.c_str(), 0, size, data.data())) return 0;
    VS_FIXEDFILEINFO* version{};
    UINT length{};
    if (!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&version), &length) ||
        length < sizeof(*version) || version->dwSignature != VS_FFI_SIGNATURE) return 0;
    return (std::uint64_t(version->dwFileVersionMS) << 32) | version->dwFileVersionLS;
}

// The title and the emulator's native DLLs share one Microsoft runtime. An
// app-local redistributable can predate the STL used to build the native side.
// Select the desktop redistributable at process creation, before import loading.
struct DesktopRuntimePolicy {
    std::vector<BYTE> data;
    LPPROC_THREAD_ATTRIBUTE_LIST list{};
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON;

    ~DesktopRuntimePolicy() { if (list) DeleteProcThreadAttributeList(list); }
    bool Configure(const std::filesystem::path& app_dir) {
        wchar_t system[MAX_PATH]{};
        const auto n = GetSystemDirectoryW(system, MAX_PATH);
        if (!n || n >= MAX_PATH) return false;
        constexpr std::uint64_t required = (14ULL << 48) | (std::uint64_t(_MSC_VER - 1900) << 32) |
                                            (std::uint64_t(_MSC_FULL_VER % 100000) << 16);
        bool older = false;
        for (const auto* name : {L"msvcp140.dll", L"vcruntime140.dll", L"vcruntime140_1.dll"}) {
            if (RuntimeFileVersion(std::filesystem::path(system) / name) < required) return false;
            const auto local = RuntimeFileVersion(app_dir / name);
            older |= local && local < required;
        }
        if (!older) return false;
        SIZE_T bytes{};
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return false;
        data.resize(bytes);
        auto* entry = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(data.data());
        if (!InitializeProcThreadAttributeList(entry, 1, 0, &bytes)) return false;
        list = entry;
        if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                       &policy, sizeof(policy), nullptr, nullptr)) return false;
        XSX_LOG_INFO("LIVE", "Selecting the installed desktop VC++ runtime for an older application-local runtime");
        return true;
    }
};

// The marker exists for the launcher's entire run. The process check also
// covers titles already started directly or with an older launcher.
DWORD AcquireTitleSlot(const std::filesystem::path& path, ScopedHandle& marker, DWORD& existing_pid) {
    ScopedHandle file(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) return GetLastError();
    BY_HANDLE_FILE_INFORMATION id{};
    if (!GetFileInformationByHandle(file.get(), &id)) return GetLastError();
    wchar_t name[80]{};
    std::swprintf(name, std::size(name), L"Local\\XSX_Title_%08lx_%08lx%08lx",
                  id.dwVolumeSerialNumber, id.nFileIndexHigh, id.nFileIndexLow);
    HANDLE mutex = CreateMutexW(nullptr, FALSE, name);
    const DWORD status = GetLastError();
    marker.reset(mutex);
    if (!mutex || status == ERROR_ALREADY_EXISTS) return status;

    ScopedHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (snapshot.get() == INVALID_HANDLE_VALUE) return GetLastError();
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.get(), &entry)) return GetLastError();
    const auto basename = path.filename();
    do {
        if (_wcsicmp(entry.szExeFile, basename.c_str()) != 0) continue;
        ScopedHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (!process) continue;
        wchar_t image[32768];
        DWORD length = static_cast<DWORD>(std::size(image));
        if (!QueryFullProcessImageNameW(process.get(), 0, image, &length)) continue;
        std::error_code ec;
        if (std::filesystem::equivalent(path, image, ec)) {
            existing_pid = entry.th32ProcessID;
            return ERROR_ALREADY_EXISTS;
        }
    } while (Process32NextW(snapshot.get(), &entry));
    const DWORD enumeration_error = GetLastError();
    return enumeration_error == ERROR_NO_MORE_FILES ? ERROR_SUCCESS : enumeration_error;
}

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
                                           const std::filesystem::path& log_file,
                                           const std::wstring& telemetry_shm_name) {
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
    if (!telemetry_shm_name.empty()) {
        UpsertEnvEntry(entries, L"XSX_TELEMETRY_SHM", telemetry_shm_name);
    }
    // Ohne diese Variable aktiviert DEBUG_ONLY_THIS_PROCESS den NT-Debug-Heap (0xBAADF00D-Fuellmuster).
    UpsertEnvEntry(entries, L"_NO_DEBUG_HEAP", L"1");

    if (_wcsicmp(exe_dir.c_str(), bin_dir.c_str()) != 0) {
        const auto sandbox_dir = bin_dir.parent_path() / L"sandbox";
        UpsertEnvEntry(entries, L"XSX_PROTECTED_DIR", exe_dir.wstring());
        UpsertEnvEntry(entries, L"XSX_SHIM_DIR", bin_dir.wstring());
        UpsertEnvEntry(entries, L"XSX_SANDBOX_DIR", sandbox_dir.wstring());
        UpsertEnvEntry(entries, L"XSX_AUTO_BIND_HWND", L"1");
        // PKT-35 (run #10f): a controlled run ends at a removed device, and only DRED enabled before the device is
        // created says which GPU work hung. On unless the caller set XSX_D3D12_DRED itself (0 turns it off).
        if (!GetEnvironmentVariableW(L"XSX_D3D12_DRED", nullptr, 0)) {
            UpsertEnvEntry(entries, L"XSX_D3D12_DRED", L"1");
        }
        if (!GetEnvironmentVariableW(L"XSX_PSO_ALLOW_STAGE", nullptr, 0) &&
            !GetEnvironmentVariableW(L"XSX_PSO_ALLOW_HASHES", nullptr, 0)) {
            UpsertEnvEntry(entries, L"XSX_PSO_ALLOW_STAGE", L"3");
        }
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
        {"gameinput.dll",                  "xsx_gi.dll",   true},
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
                if (lower == "xboxbvhbuilder.dll") {
                    wchar_t force_buf[8]{};
                    const bool force_shim =
                        (GetEnvironmentVariableW(L"XSX_FORCE_SHIM_BVH", force_buf, 8u) > 0u && force_buf[0] == L'1');
                    if (!force_shim && std::filesystem::exists(game_dir / dll_name, ec) &&
                        std::filesystem::file_size(game_dir / dll_name, ec) >= 4096u) {
                        XSX_LOG_INFO("LIVE", std::string("Using native game ") + dll_name + " (no xsx_bvh override)");
                        continue;
                    }
                }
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

std::string Utf8(const wchar_t* text) {
    if (!text) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return {};
    std::string utf8(static_cast<std::size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8.data(), bytes, nullptr, nullptr);
    return utf8;
}

// PE header fields that identify a module image in a process (AUD-009).
struct ImageIdentity {
    DWORD time_date_stamp = 0;
    DWORD size_of_image = 0;
    bool valid = false;
};
ImageIdentity ReadImageIdentity(HANDLE proc, std::uintptr_t base) noexcept {
    ImageIdentity id;
    IMAGE_DOS_HEADER dos{};
    SIZE_T got = 0;
    if (!base || !ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(base), &dos, sizeof(dos), &got) ||
        dos.e_magic != IMAGE_DOS_SIGNATURE)
        return id;
    IMAGE_NT_HEADERS64 nt{};
    if (!ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(base + dos.e_lfanew), &nt, sizeof(nt), &got) ||
        nt.Signature != IMAGE_NT_SIGNATURE)
        return id;
    id.time_date_stamp = nt.FileHeader.TimeDateStamp;
    id.size_of_image = nt.OptionalHeader.SizeOfImage;
    id.valid = true;
    return id;
}
void LogImageIdentity(const char* role, const std::string& path, const ImageIdentity& id) {
    char fields[80]{};
    if (id.valid) {
        std::snprintf(fields, sizeof(fields), " (TimeDateStamp=0x%08lX SizeOfImage=0x%lX)",
                      static_cast<unsigned long>(id.time_date_stamp), static_cast<unsigned long>(id.size_of_image));
    } else {
        std::snprintf(fields, sizeof(fields), " (PE header unreadable)");
    }
    XSX_LOG_INFO("LIVE", std::string(role) + ": " + path + fields);
}

// The emulator's own shims; each must come from the launcher's directory (AUD-012). Lower case.
bool IsEmulatorShim(const std::string& name) {
    return name == "xsx_core.dll" || name == "xmem.dll" || name == "d3d12_xs.dll" || name == "xcrdapi.dll" ||
           name == "xgameruntime.dll" || name == "xg_xs.dll" || (name.rfind("xsx_", 0) == 0 && name.ends_with(".dll"));
}
// Modules whose binaries identify a run (AUD-009): the shims and the D3D12 runtime core.
bool IsIdentityModule(const std::string& name) { return IsEmulatorShim(name) || name == "d3d12core.dll"; }

// AUD-005: title assertions (int 3) skipped at reviewed addresses only. RAGE asserts at
// game_scarlett_master.exe+0x247AF2D when the emulated allocation info misses its backbuffer budget
// (audit-paket-25); the title continues with the next instruction.
struct SoftAssertSite {
    const char* module; // lower case
    std::uintptr_t rva;
};
constexpr SoftAssertSite kSoftAssertSites[] = {{"game_scarlett_master.exe", 0x247AF2Du}};

// Exit code when an emulator shim was loaded from outside the launcher's directory.
constexpr int kShimOutsideBinExit = 3;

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

        if (code == EXCEPTION_ACCESS_VIOLATION && ctx.Rsi >= 0x10000ULL) {
            std::uint64_t mem_q[12]{};
            const std::uintptr_t base_q = static_cast<std::uintptr_t>(ctx.Rsi & ~7ULL) - 0x20u;
            if (ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(base_q), mem_q, sizeof(mem_q), &got) && got >= 64) {
                std::string mline = "Mem[RSI-0x20..+0x40]:";
                for (std::size_t i = 0; i < got / 8u; ++i) {
                    char qbuf[40]{};
                    const int rel = static_cast<int>(i * 8) - 0x20;
                    std::snprintf(qbuf, sizeof(qbuf), " [%+d]=0x%llX", rel, static_cast<unsigned long long>(mem_q[i]));
                    mline += qbuf;
                }
                XSX_LOG_ERROR("LIVE", mline);
            }
        }
    }
    CloseHandle(th);
}

struct WatchObjConfig {
    bool enabled = false;
    std::uintptr_t entry_rva = 0;
    std::uintptr_t exit_rva = 0;
    std::uintptr_t watched_addr = 0;
    std::uint32_t hits = 0;
};

WatchObjConfig ParseWatchObjEnv() noexcept {
    WatchObjConfig cfg{};
    wchar_t buf[128]{};
    const DWORD n = GetEnvironmentVariableW(L"XSX_WATCH_OBJ_RVA", buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0u || n >= std::size(buf)) return cfg;
    wchar_t* end1 = nullptr;
    const unsigned long long r1 = std::wcstoull(buf, &end1, 16);
    if (!end1 || *end1 != L',') return cfg;
    wchar_t* end2 = nullptr;
    const unsigned long long r2 = std::wcstoull(end1 + 1, &end2, 16);
    if (r1 != 0ULL && r2 != 0ULL) {
        cfg.enabled = true;
        cfg.entry_rva = static_cast<std::uintptr_t>(r1);
        cfg.exit_rva = static_cast<std::uintptr_t>(r2);
    }
    return cfg;
}

void ApplyHardwareBreakpointsToThread(DWORD tid,
                                      std::uintptr_t exec_bp1,
                                      std::uintptr_t exec_bp2,
                                      std::uintptr_t write_wp0) noexcept {
    HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, tid);
    if (!th) return;
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(th, &ctx)) {
        ctx.Dr0 = static_cast<DWORD64>(write_wp0);
        ctx.Dr1 = static_cast<DWORD64>(exec_bp1);
        ctx.Dr2 = static_cast<DWORD64>(exec_bp2);
        DWORD64 dr7 = 0ULL;
        if (write_wp0 != 0u) {
            // L0=1, RW0=01 (write only), LEN0=10 (8-byte qword)
            dr7 |= (1ULL << 0) | (1ULL << 16) | (2ULL << 18);
        }
        if (exec_bp1 != 0u) {
            // L1=1, RW1=00 (exec), LEN1=00 (1-byte)
            dr7 |= (1ULL << 2);
        }
        if (exec_bp2 != 0u) {
            // L2=1, RW2=00 (exec), LEN2=00 (1-byte)
            dr7 |= (1ULL << 4);
        }
        ctx.Dr7 = dr7;
        ctx.Dr6 = 0ULL;
        (void)SetThreadContext(th, &ctx);
    }
    CloseHandle(th);
}

// MSVC-C++-Exception (0xE06D7363, x64): Info[1]=Objekt, Info[2]=ThrowInfo-RVA-Basis, Info[3]=Image-Base.
// ThrowInfo{attr, pmfnUnwind, pForwardCompat, pCatchableTypeArray} -> CatchableTypeArray{n, rva[]}
// -> CatchableType{props, pType, ...} -> TypeDescriptor{vft, spare, name[]}.
void DumpCppExceptionInfo(HANDLE proc, const EXCEPTION_RECORD& rec) {
    if (rec.NumberParameters < 4u || rec.ExceptionInformation[0] != 0x19930520u) return;
    const auto obj = static_cast<std::uintptr_t>(rec.ExceptionInformation[1]);
    const auto throw_info = static_cast<std::uintptr_t>(rec.ExceptionInformation[2]);
    const auto image_base = static_cast<std::uintptr_t>(rec.ExceptionInformation[3]);
    if (throw_info == 0u || image_base == 0u) return;
    auto read = [proc](std::uintptr_t a, void* out, std::size_t n) {
        SIZE_T got = 0;
        return ReadProcessMemory(proc, reinterpret_cast<LPCVOID>(a), out, n, &got) != FALSE && got == n;
    };
    std::uint32_t ti[4]{};
    std::int32_t cta_count = 0;
    std::uint32_t ct_rva = 0;
    std::uint32_t ct[2]{};
    char name[128]{};
    if (!read(throw_info, ti, sizeof(ti)) || ti[3] == 0u ||
        !read(image_base + ti[3], &cta_count, sizeof(cta_count)) || cta_count <= 0 ||
        !read(image_base + ti[3] + 4u, &ct_rva, sizeof(ct_rva)) ||
        !read(image_base + ct_rva, ct, sizeof(ct)) || ct[1] == 0u ||
        !read(image_base + ct[1] + 16u, name, sizeof(name) - 1u)) {
        return;
    }
    std::uint64_t payload[2]{};
    std::string info = std::string("C++ exception type=") + name;
    if (obj != 0u && read(obj, payload, sizeof(payload))) {
        char hx[80]{};
        std::snprintf(hx, sizeof(hx), " obj[0]=0x%llX obj[8]=0x%llX", static_cast<unsigned long long>(payload[0]),
                      static_cast<unsigned long long>(payload[1]));
        info += hx;
        char what[160]{};
        if (payload[1] > 0x10000u && read(static_cast<std::uintptr_t>(payload[1]), what, sizeof(what) - 1u)) {
            bool printable = what[0] != '\0';
            for (const char* p = what; *p && printable; ++p) {
                printable = static_cast<unsigned char>(*p) >= 0x20u && static_cast<unsigned char>(*p) < 0x7Fu;
            }
            if (printable) info += std::string(" what=\"") + what + "\"";
        }
    }
    XSX_LOG_ERROR("LIVE", info);
}

} // namespace

namespace {

// Capture call stacks from the controlled child on request.
void SampleTitleThreads(HANDLE process, const std::vector<DWORD>& tids,
                        const std::vector<LoadedModuleInfo>& modules) {
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_EXACT_SYMBOLS);
    if (!SymRefreshModuleList(process) && !SymInitializeW(process, nullptr, TRUE)) return;
    for (DWORD id : tids) {
        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
        if (!thread) continue;
        PWSTR description = nullptr;
        GetThreadDescription(thread, &description);
        std::string name;
        if (description) {
            char utf8[320]{};
            WideCharToMultiByte(CP_UTF8, 0, description, -1, utf8, sizeof(utf8), nullptr, nullptr);
            name = utf8;
            LocalFree(description);
        }
        DWORD64 frames[28]{};  // PKT-51: deep enough to reach the shim function below a wait in ntdll
        unsigned count = 0;
        if (SuspendThread(thread) != DWORD(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(thread, &ctx)) {
                STACKFRAME64 frame{};
                frame.AddrPC = {ctx.Rip, 0, AddrModeFlat};
                frame.AddrFrame = {ctx.Rbp, 0, AddrModeFlat};
                frame.AddrStack = {ctx.Rsp, 0, AddrModeFlat};
                frames[count++] = ctx.Rip;
                while (count < std::size(frames) &&
                       StackWalk64(IMAGE_FILE_MACHINE_AMD64, process, thread, &frame, &ctx,
                                   nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) &&
                       frame.AddrPC.Offset) frames[count++] = frame.AddrPC.Offset;
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
        std::string line = "T" + std::to_string(id) + " [" + name + "]";
        for (unsigned i = 0; i < count; ++i) {
            line += " | " + FormatRemoteAddress(modules, frames[i]);
            alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + MAX_SYM_NAME]{};
            auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = MAX_SYM_NAME;
            DWORD64 displacement = 0;
            if (SymFromAddr(process, frames[i], &displacement, symbol)) {
                line += ' ';
                line += symbol->Name;
            }
        }
        XSX_LOG_INFO("THREAD_SAMPLE", line);
    }
}

// Symbolisierter Stack-Scan des aktuell (im Debug-Event) angehaltenen Threads.
void DumpSymbolizedStackScan(HANDLE proc, DWORD tid, const std::vector<LoadedModuleInfo>& mods, const char* reason) {
    static bool sym_ready = false;
    if (!sym_ready) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_EXACT_SYMBOLS);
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

// PKT-27 (RA P1-09, C-10): a small dump of the title (thread stacks, modules, handles) next to the run's log, written
// before the launcher ends the run on a device loss or a timeout. A full-memory dump of the title would be tens of GB.
// `extra` adds minidump content. PKT-52 (DEC-229): a fatal access violation (run #10bo: the title read a pointer
// 0xFE6410F8EEAE0000 at +0x33F32) is written with MiniDumpWithIndirectlyReferencedMemory, so the memory around the
// registers and stack values of every thread is in the dump without writing the whole 30 GB process.
void WriteRunDump(HANDLE process, DWORD pid, const std::filesystem::path& log_file, const char* reason,
                  MINIDUMP_TYPE extra = MiniDumpNormal) {
    std::filesystem::path dump = log_file.empty() ? std::filesystem::path("xsx_run") : log_file;
    dump.replace_extension();
    dump += std::string("_") + reason + ".dmp";
    const HANDLE file = CreateFileW(dump.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        XSX_LOG_ERROR("LIVE", "Run dump could not be created: " + dump.string());
        return;
    }
    const auto type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules |
                                                 MiniDumpWithHandleData | MiniDumpWithProcessThreadData | extra);
    const BOOL ok = MiniDumpWriteDump(process, pid, file, type, nullptr, nullptr, nullptr);
    const DWORD err = ok ? 0u : GetLastError();
    CloseHandle(file);
    if (ok) XSX_LOG_INFO("LIVE", "Run dump written: " + dump.string());
    else XSX_LOG_ERROR("LIVE", "Run dump failed (error " + std::to_string(err) + "): " + dump.string());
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

    ScopedHandle title_marker;
    DWORD existing_pid = 0;
    const DWORD slot = AcquireTitleSlot(exe_path, title_marker, existing_pid);
    if (slot != ERROR_SUCCESS) {
        if (slot == ERROR_ALREADY_EXISTS) {
            XSX_LOG_WARN("LIVE", "Title already running or starting" +
                (existing_pid ? " (PID " + std::to_string(existing_pid) + ")" : std::string{}));
        } else {
            XSX_LOG_ERROR("LIVE", "Could not check title instance, Win32 error " + std::to_string(slot));
        }
        return static_cast<int>(slot);
    }

    const auto bin_dir = GetLauncherBinDir();
    const auto exe_dir = exe_path.parent_path();
    static std::atomic<std::uint32_t> shm_seq{0};
    const std::wstring shm_name = L"Local\\XsxTelemetry_" + std::to_wstring(GetCurrentProcessId()) +
                                  L"_" + std::to_wstring(shm_seq.fetch_add(1u, std::memory_order_relaxed));
    xsx::TelemetrySharedBlock* shm_telemetry = nullptr;
    void* shm_handle = xsx::CreateTelemetrySharedMemory(shm_name, &shm_telemetry);

    auto env_block = BuildChildEnvironment(bin_dir, exe_dir, log_file, shm_telemetry ? shm_name : std::wstring{});
    const std::wstring app_path = exe_path.wstring();
    const std::wstring work_dir = exe_dir.wstring();

    const UINT prev_err_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    STARTUPINFOEXW si{};
    DesktopRuntimePolicy runtime;
    const bool prefer_desktop = runtime.Configure(exe_dir);
    si.StartupInfo.cb = prefer_desktop ? sizeof(si) : sizeof(STARTUPINFOW);
    if (prefer_desktop) si.lpAttributeList = runtime.list;
    PROCESS_INFORMATION pi{};

    // AUD-009: the build, command line, timeout and XSX_* settings of this run.
    {
        wchar_t self_path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, self_path, MAX_PATH);
        XSX_LOG_INFO("LIVE", std::string("Launcher build ") + XSX_BUILD_COMMIT + (XSX_BUILD_DIRTY ? "-dirty" : "") +
                                 ", xsx_core.dll build " + xsx::BuildIdentity());
        LogImageIdentity("Launcher", Utf8(self_path),
                         ReadImageIdentity(GetCurrentProcess(), reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr))));
        HMODULE core = nullptr;
        wchar_t core_path[MAX_PATH]{};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&xsx::BuildIdentity), &core) &&
            GetModuleFileNameW(core, core_path, MAX_PATH))
            LogImageIdentity("Launcher module", Utf8(core_path),
                             ReadImageIdentity(GetCurrentProcess(), reinterpret_cast<std::uintptr_t>(core)));
        XSX_LOG_INFO("LIVE", "Command line: " + Utf8(GetCommandLineW()));
        XSX_LOG_INFO("LIVE", "timeout_ms=" + std::to_string(timeout_ms));
        for (const wchar_t* entry = env_block.data(); entry && *entry; entry += std::wcslen(entry) + 1) {
            if (_wcsnicmp(entry, L"XSX_", 4) == 0) XSX_LOG_INFO("LIVE", "Child environment " + Utf8(entry));
        }
    }
    XSX_LOG_INFO("LIVE", "Launching controlled process: " + exe_path.string());
    const BOOL created = CreateProcessW(
        app_path.c_str(),
        nullptr,
        nullptr,
        nullptr,
        FALSE,
        DEBUG_ONLY_THIS_PROCESS | CREATE_SUSPENDED | CREATE_UNICODE_ENVIRONMENT |
            (prefer_desktop ? EXTENDED_STARTUPINFO_PRESENT : 0u),
        env_block.data(),
        work_dir.empty() ? nullptr : work_dir.c_str(),
        &si.StartupInfo,
        &pi);
    const DWORD create_error = created ? ERROR_SUCCESS : GetLastError();
    SetErrorMode(prev_err_mode);

    if (!created) {
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "CreateProcessW failed err=%lu", create_error);
        XSX_LOG_ERROR("LIVE", msg);
        xsx::CloseTelemetrySharedMemory(shm_handle, shm_telemetry);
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
    std::size_t soft_assert_skips = 0u;
    std::unordered_map<std::uintptr_t, std::uint32_t> soft_assert_hits;
    int av_stack_scans = 0;
    std::uint64_t clzero_passes = 0u;
    std::uint64_t fc_cpp_exceptions = 0u;
    std::uint64_t cpp_exception_total = 0u; // every first-chance C++ exception (AUD-009)
    WatchObjConfig watch_cfg = ParseWatchObjEnv();
    std::vector<DWORD> live_tids{pi.dwThreadId};
    bool saw_removing_device = false;
    bool dred_grace_used = false;
    bool device_loss_ended = false;
    HANDLE dred_paused_thread = nullptr;
    std::chrono::steady_clock::time_point dred_grace_deadline{};
    // XSX_SAMPLE_THREADS_MS samples every title thread at the given run times in ms. PKT-51 (DEC-229): it takes a
    // comma-separated list ("90000,95000,100000"), so a phase such as the loading screen can be sampled several
    // times; a single value works as before.
    char sample_at[256]{};
    GetEnvironmentVariableA("XSX_SAMPLE_THREADS_MS", sample_at, sizeof(sample_at));
    std::vector<long long> sample_times;
    for (const char* p = sample_at; *p;) {
        char* end = nullptr;
        const long long ms = std::strtoll(p, &end, 10);
        if (end == p) break;
        if (ms > 0) sample_times.push_back(ms);
        while (*end == ' ' || *end == '\t') ++end;  // "90000 ,95000" (Hydrogen's review)
        p = (*end == ',') ? end + 1 : end;
    }
    std::sort(sample_times.begin(), sample_times.end());
    std::size_t next_sample = 0;
    const bool sample_fatal = GetEnvironmentVariableW(L"XSX_SAMPLE_FATAL_THREADS", nullptr, 0) != 0;
    // PKT-41 (DEC-221): XSX_SAMPLE_STALL_THREADS=1 samples every title thread when no PresentX frame came for 8 s
    // (and again at 20 s of the same stall). Runs #10u/#10v ended in a title watchdog after ~30 s without a frame;
    // samples taken only at that crash showed where threads stood at the end, not during the stall.
    const bool sample_stalls = GetEnvironmentVariableW(L"XSX_SAMPLE_STALL_THREADS", nullptr, 0) != 0;
    std::uint64_t stall_frames = 0;
    auto stall_since = std::chrono::steady_clock::now();
    int stall_samples = 0;

    while (running) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start_time).count();
        if (next_sample < sample_times.size() && elapsed >= sample_times[next_sample]) {
            while (next_sample < sample_times.size() && elapsed >= sample_times[next_sample]) ++next_sample;
            SampleTitleThreads(pi.hProcess, live_tids, mods);
        }
        if (sample_stalls && shm_telemetry) {
            const auto frames = shm_telemetry->present_frames.load(std::memory_order_relaxed);
            const auto now = std::chrono::steady_clock::now();
            if (frames != stall_frames) {
                stall_frames = frames;
                stall_since = now;
                stall_samples = 0;
            } else if (frames > 0u && stall_samples < 2) {
                const auto stalled_ms =
                    std::chrono::duration_cast<std::chrono::milliseconds>(now - stall_since).count();
                if (stalled_ms >= (stall_samples == 0 ? 8000 : 20000)) {
                    ++stall_samples;
                    XSX_LOG_WARN("LIVE", "No PresentX frame for " + std::to_string(stalled_ms) + " ms after frame " +
                                             std::to_string(frames) + "; sampling title threads (" +
                                             std::to_string(stall_samples) + "/2)");
                    SampleTitleThreads(pi.hProcess, live_tids, mods);
                }
            }
        }
        if (timeout_ms > 0 && elapsed >= static_cast<long long>(timeout_ms)) {
            timed_out = true;
            XSX_LOG_WARN("LIVE", "Controlled execution timeout reached; terminating child process");
            SampleTitleThreads(pi.hProcess, live_tids, mods);
            WriteRunDump(pi.hProcess, pi.dwProcessId, log_file, "timeout");
            TerminateProcess(pi.hProcess, 124);
            DebugActiveProcessStop(pi.dwProcessId);
            break;
        }

        if (dred_paused_thread != nullptr) {
            const std::uint32_t dred_st = shm_telemetry
                ? shm_telemetry->dred_collection_state.load(std::memory_order_acquire)
                : 2u;
            const bool done_or_expired = (dred_st == 2u) || (std::chrono::steady_clock::now() >= dred_grace_deadline);
            if (done_or_expired) {
                XSX_LOG_INFO("LIVE", dred_st == 2u
                    ? "DRED report flushed; resuming paused second-chance exception thread"
                    : "DRED grace window elapsed; resuming paused second-chance exception thread");
                ResumeThread(dred_paused_thread);
                CloseHandle(dred_paused_thread);
                dred_paused_thread = nullptr;
            }
        }

        // PKT-27 (RA P1-09): a removed device ends the run once its DRED report and the allocation trace are flushed.
        // The title cannot recover from it, and waiting for fences that never complete only costs the timeout.
        if (!device_loss_ended && dred_paused_thread == nullptr && shm_telemetry &&
            shm_telemetry->device_removed_count.load(std::memory_order_acquire) > 0u &&
            shm_telemetry->dred_collection_state.load(std::memory_order_acquire) == 2u) {
            device_loss_ended = true;
            XSX_LOG_ERROR("LIVE", "Device removed and its DRED collection finished (the DRED lines above, or why there are none); ending the run with exit code 0x887A0006");
            SampleTitleThreads(pi.hProcess, live_tids, mods);
            WriteRunDump(pi.hProcess, pi.dwProcessId, log_file, "device_removed");
            TerminateProcess(pi.hProcess, 0x887A0006u);
        }

        DEBUG_EVENT ev{};
        if (!WaitForDebugEvent(&ev, dred_paused_thread ? 25u : 100u)) {
            const DWORD err = GetLastError();
            if (err == ERROR_SEM_TIMEOUT) {
                continue;
            }
            break;
        }

        DWORD cont_status = DBG_CONTINUE;
        switch (ev.dwDebugEventCode) {
            case CREATE_PROCESS_DEBUG_EVENT: {
                const std::string main_path = DescribePathFromHandle(ev.u.CreateProcessInfo.hFile);
                if (ev.u.CreateProcessInfo.hFile) {
                    CloseHandle(ev.u.CreateProcessInfo.hFile);
                }
                const auto base = reinterpret_cast<std::uintptr_t>(ev.u.CreateProcessInfo.lpBaseOfImage);
                mods.push_back(LoadedModuleInfo{
                    base, ReadRemoteImageSize(pi.hProcess, base), exe_path.filename().string()});
                XSX_LOG_INFO("LIVE", "Child process created (" + exe_path.filename().string() + ")");
                LogImageIdentity("Main module", main_path, ReadImageIdentity(pi.hProcess, base));
                break;
            }

            case CREATE_THREAD_DEBUG_EVENT: {
                if (ev.u.CreateThread.hThread) {
                    CloseHandle(ev.u.CreateThread.hThread);
                }
                live_tids.push_back(ev.dwThreadId);
                if (watch_cfg.enabled && !mods.empty()) {
                    ApplyHardwareBreakpointsToThread(ev.dwThreadId,
                                                     mods.front().base + watch_cfg.entry_rva,
                                                     mods.front().base + watch_cfg.exit_rva,
                                                     watch_cfg.watched_addr);
                }
                break;
            }

            case EXIT_THREAD_DEBUG_EVENT: {
                live_tids.erase(std::remove(live_tids.begin(), live_tids.end(), ev.dwThreadId), live_tids.end());
                break;
            }

            case LOAD_DLL_DEBUG_EVENT: {
                const std::string dll_path = DescribePathFromHandle(ev.u.LoadDll.hFile);
                // AUD-012: an emulator shim must come from the launcher's directory.
                const std::string short_name = std::filesystem::path(dll_path).filename().string();
                const std::string lower_name = ToLowerAscii(short_name);
                bool shim_outside_bin = false;
                if (ev.u.LoadDll.hFile && IsEmulatorShim(lower_name)) {
                    wchar_t wide_path[MAX_PATH * 2]{};
                    const DWORD n = GetFinalPathNameByHandleW(ev.u.LoadDll.hFile, wide_path, static_cast<DWORD>(std::size(wide_path)),
                                                              FILE_NAME_NORMALIZED);
                    std::error_code dir_ec;
                    shim_outside_bin = n == 0 || n >= std::size(wide_path) ||
                        !std::filesystem::equivalent(std::filesystem::path(wide_path).parent_path(), bin_dir, dir_ec);
                }
                if (ev.u.LoadDll.hFile) {
                    CloseHandle(ev.u.LoadDll.hFile);
                }
                const auto base = reinterpret_cast<std::uintptr_t>(ev.u.LoadDll.lpBaseOfDll);
                mods.push_back(LoadedModuleInfo{base, ReadRemoteImageSize(pi.hProcess, base), short_name});
                XSX_LOG_INFO("LIVE", "Loaded DLL: " + dll_path);
                if (IsIdentityModule(lower_name)) LogImageIdentity("Module", dll_path, ReadImageIdentity(pi.hProcess, base));
                if (shim_outside_bin) {
                    XSX_LOG_ERROR("LIVE", "Emulator shim " + short_name + " was loaded from " + dll_path + " instead of " +
                                              bin_dir.string() + "; stopping the title");
                    TerminateProcess(pi.hProcess, static_cast<UINT>(kShimOutsideBinExit));
                }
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
                        std::string raw(ods.nDebugStringLength, '\0');
                        SIZE_T got = 0;
                        if (ReadProcessMemory(pi.hProcess, ods.lpDebugStringData, raw.data(), raw.size(), &got)) {
                            const std::size_t alen = strnlen(raw.data(), got);
                            if (alen == sizeof(xsx::kBackingChangedCheckpoint) - 1 &&
                                std::memcmp(raw.data(), xsx::kBackingChangedCheckpoint, alen) == 0 &&
                                GetEnvironmentVariableW(L"XSX_SHARED_BUFFER_MIN_BYTES", nullptr, 0)) {
                                XSX_LOG_WARN("LIVE", "Controlled buffer comparison stopped after a guest mapping change");
                                if (!TerminateProcess(pi.hProcess, xsx::kBackingChangedExit))
                                    XSX_LOG_ERROR("LIVE", "Could not stop the controlled buffer comparison");
                                break;
                            }
                            const bool draw_checkpoint = alen == sizeof(xsx::kDrawSubmitCheckpoint) - 1 &&
                                std::memcmp(raw.data(), xsx::kDrawSubmitCheckpoint, alen) == 0 &&
                                xsx::StopBeforeCapturedDraw();
                            const bool submit_checkpoint = alen == sizeof(xsx::kTracedSubmitCheckpoint) - 1 &&
                                std::memcmp(raw.data(), xsx::kTracedSubmitCheckpoint, alen) == 0 &&
                                xsx::TracedSubmitCheckpointEnabled();
                            if (draw_checkpoint || submit_checkpoint) {
                                XSX_LOG_INFO("LIVE", draw_checkpoint ? "Requested capture checkpoint reached before native draw submission" :
                                    "Requested diagnostic checkpoint reached before native queue submission");
                                if (!TerminateProcess(pi.hProcess, xsx::kCaptureCheckpointExit))
                                    XSX_LOG_ERROR("LIVE", "Could not stop the controlled child at the capture checkpoint");
                                break;
                            }
                            std::string s;
                            if (alen > 0u) {
                                const int wlen = MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(alen), nullptr, 0);
                                if (wlen > 0) {
                                    std::wstring ws(static_cast<std::size_t>(wlen), L'\0');
                                    MultiByteToWideChar(CP_ACP, 0, raw.data(), static_cast<int>(alen), ws.data(), wlen);
                                    const int ulen = WideCharToMultiByte(CP_UTF8, 0, ws.data(), wlen, nullptr, 0, nullptr, nullptr);
                                    if (ulen > 0) {
                                        s.resize(static_cast<std::size_t>(ulen), '\0');
                                        WideCharToMultiByte(CP_UTF8, 0, ws.data(), wlen, s.data(), ulen, nullptr, nullptr);
                                    }
                                }
                            }
                            while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) {
                                s.pop_back();
                            }
                            XSX_LOG_INFO("CHILD_DBG", s);
                            if (s.find("Removing Device") != std::string::npos) {
                                saw_removing_device = true;
                                if (shm_telemetry) {
                                    shm_telemetry->device_removed_count.fetch_add(1u, std::memory_order_relaxed);
                                }
                                DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods, "D3D12 Removing Device");
                            }
                        }
                    } else {
                        std::wstring ws(ods.nDebugStringLength, L'\0');
                        SIZE_T got = 0;
                        if (ReadProcessMemory(pi.hProcess, ods.lpDebugStringData, ws.data(),
                                              ws.size() * sizeof(wchar_t), &got)) {
                            const std::size_t wlen = wcsnlen(ws.data(), got / sizeof(wchar_t));
                            const int n = (wlen > 0u)
                                              ? WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(wlen),
                                                                    nullptr, 0, nullptr, nullptr)
                                              : 0;
                            if (n > 0) {
                                std::string s(static_cast<std::size_t>(n), '\0');
                                WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(wlen),
                                                    s.data(), n, nullptr, nullptr);
                                XSX_LOG_INFO("CHILD_DBG", s);
                                if (s.find("Removing Device") != std::string::npos) {
                                    saw_removing_device = true;
                                }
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
                    if (watch_cfg.enabled && !mods.empty()) {
                        for (DWORD tid : live_tids) {
                            ApplyHardwareBreakpointsToThread(tid,
                                                             mods.front().base + watch_cfg.entry_rva,
                                                             mods.front().base + watch_cfg.exit_rva,
                                                             0u);
                        }
                    }
                    cont_status = DBG_CONTINUE;
                    break;
                }

                if (watch_cfg.enabled && code == EXCEPTION_SINGLE_STEP && !mods.empty()) {
                    const std::uintptr_t bp1 = mods.front().base + watch_cfg.entry_rva;
                    const std::uintptr_t bp2 = mods.front().base + watch_cfg.exit_rva;
                    HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, ev.dwThreadId);
                    if (th) {
                        CONTEXT ctx{};
                        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER | CONTEXT_DEBUG_REGISTERS;
                        if (GetThreadContext(th, &ctx)) {
                            const DWORD64 dr6 = ctx.Dr6;
                            if ((dr6 & 0x1ULL) != 0ULL && watch_cfg.watched_addr != 0u) {
                                std::uint64_t new_val = 0;
                                SIZE_T got = 0;
                                (void)ReadProcessMemory(pi.hProcess, reinterpret_cast<LPCVOID>(watch_cfg.watched_addr),
                                                        &new_val, sizeof(new_val), &got);
                                if (watch_cfg.hits++ < 8u) {
                                    char wmsg[224]{};
                                    std::snprintf(wmsg, sizeof(wmsg),
                                                  "WATCHPOINT HIT #%u on [0x%llX] -> new_qword=0x%llX at %s (T%lu)",
                                                  watch_cfg.hits,
                                                  static_cast<unsigned long long>(watch_cfg.watched_addr),
                                                  static_cast<unsigned long long>(new_val),
                                                  FormatRemoteAddress(mods, static_cast<std::uintptr_t>(ctx.Rip)).c_str(),
                                                  ev.dwThreadId);
                                    XSX_LOG_ERROR("LIVE", wmsg);
                                    DumpThreadDiagnostics(pi.hProcess, ev.dwThreadId, static_cast<std::uintptr_t>(ctx.Rip),
                                                          code, ex.dwFirstChance, mods);
                                    DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods, "watchpoint write");
                                }
                                ctx.Dr6 = 0ULL;
                                ctx.EFlags |= 0x10000u;
                                (void)SetThreadContext(th, &ctx);
                                CloseHandle(th);
                                cont_status = DBG_CONTINUE;
                                break;
                            }
                            if ((dr6 & 0x2ULL) != 0ULL || ctx.Rip == bp1) {
                                watch_cfg.watched_addr = static_cast<std::uintptr_t>(ctx.Rcx & ~7ULL);
                                ctx.Dr6 = 0ULL;
                                ctx.EFlags |= 0x10000u;
                                (void)SetThreadContext(th, &ctx);
                                CloseHandle(th);
                                for (DWORD tid : live_tids) {
                                    ApplyHardwareBreakpointsToThread(tid, bp1, bp2, watch_cfg.watched_addr);
                                }
                                cont_status = DBG_CONTINUE;
                                break;
                            }
                            if ((dr6 & 0x4ULL) != 0ULL || ctx.Rip == bp2) {
                                watch_cfg.watched_addr = 0u;
                                ctx.Dr6 = 0ULL;
                                ctx.EFlags |= 0x10000u;
                                (void)SetThreadContext(th, &ctx);
                                CloseHandle(th);
                                for (DWORD tid : live_tids) {
                                    ApplyHardwareBreakpointsToThread(tid, bp1, bp2, 0u);
                                }
                                cont_status = DBG_CONTINUE;
                                break;
                            }
                        }
                        CloseHandle(th);
                    }
                }

                // Emulate MONITORX/MWAITX/CLZERO ([67] 0F 01 FA..FC) and CLWB (66 [REX] 0F AE /6) via child VEH (xmem.dll)
                if (code == EXCEPTION_ILLEGAL_INSTRUCTION) {
                    unsigned char op[8]{};
                    SIZE_T got = 0;
                    if (ex.dwFirstChance != 0 &&
                        ReadProcessMemory(pi.hProcess, ex.ExceptionRecord.ExceptionAddress, op, sizeof(op), &got) && got >= 3) {
                        const std::size_t p67 = (op[0] == 0x67u) ? 1u : 0u;
                        const bool is_amd_0f01 = (p67 + 2u < got && op[p67] == 0x0Fu && op[p67 + 1u] == 0x01u &&
                                                  (op[p67 + 2u] >= 0xFAu && op[p67 + 2u] <= 0xFCu));
                        std::size_t p = (op[0] == 0x66u) ? 1u : 0u;
                        if (p == 1u && got >= 5 && op[1] >= 0x40u && op[1] <= 0x4Fu) ++p;
                        const bool is_clwb = (p > 0u && p + 2u < got && op[p] == 0x0Fu && op[p + 1u] == 0xAEu &&
                                              ((op[p + 2u] & 0x38u) == 0x30u) && ((op[p + 2u] >> 6) != 3u));
                        xsx::cpu::Sse4aBitField sse4a{};
                        if (is_amd_0f01 || is_clwb || xsx::cpu::DecodeSse4a(op, got, sse4a)) {
                            if (clzero_passes++ == 0u) {
                                XSX_LOG_INFO("LIVE", "Guest CPU instruction delegated to xmem.dll compatibility handler");
                            }
                            cont_status = DBG_EXCEPTION_NOT_HANDLED;
                            break;
                        }
                    }
                }

                const auto addr = reinterpret_cast<std::uintptr_t>(ex.ExceptionRecord.ExceptionAddress);

                // AUD-005: a title assertion (int 3) is skipped only at a reviewed address, by continuing
                // with the next instruction. RAX and the stack slots [rsp+70h]/[rsp+78h] are logged, so the
                // state after the skip stays traceable. Any other int 3 goes to the title, with diagnostics.
                if (code == EXCEPTION_BREAKPOINT && ex.dwFirstChance != 0) {
                    const LoadedModuleInfo* owner = nullptr;
                    for (const auto& m : mods) {
                        if (addr >= m.base && addr < m.base + m.size) {
                            owner = &m;
                            break;
                        }
                    }
                    bool reviewed = false;
                    for (const auto& site : kSoftAssertSites)
                        reviewed |= owner && addr - owner->base == site.rva && ToLowerAscii(owner->name) == site.module;
                    unsigned char op = 0;
                    SIZE_T got = 0;
                    if (reviewed && ReadProcessMemory(pi.hProcess, ex.ExceptionRecord.ExceptionAddress, &op, 1, &got) &&
                        got == 1 && op == 0xCC) {
                        HANDLE th = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, ev.dwThreadId);
                        CONTEXT ctx{};
                        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                        if (th && GetThreadContext(th, &ctx)) {
                            std::uint64_t slot70 = 0, slot78 = 0;
                            (void)ReadProcessMemory(pi.hProcess, reinterpret_cast<LPCVOID>(ctx.Rsp + 0x70u), &slot70, sizeof(slot70), nullptr);
                            (void)ReadProcessMemory(pi.hProcess, reinterpret_cast<LPCVOID>(ctx.Rsp + 0x78u), &slot78, sizeof(slot78), nullptr);
                            ctx.Rip = static_cast<DWORD64>(addr + 1u);
                            if (SetThreadContext(th, &ctx)) {
                                ++soft_assert_skips;
                                if (shm_telemetry) {
                                    shm_telemetry->workaround_soft_assert_skip.fetch_add(1u, std::memory_order_relaxed);
                                }
                                if (++soft_assert_hits[addr] <= 8u) {
                                    char regs[160]{};
                                    std::snprintf(regs, sizeof(regs),
                                                  ": RIP = address + 1, RAX=0x%llX [rsp+70h]=0x%llX [rsp+78h]=0x%llX (hit %u)",
                                                  static_cast<unsigned long long>(ctx.Rax), static_cast<unsigned long long>(slot70),
                                                  static_cast<unsigned long long>(slot78), soft_assert_hits[addr]);
                                    XSX_LOG_WARN("LIVE", "Skipped reviewed title assertion (int 3) at " + FormatRemoteAddress(mods, addr) + regs);
                                }
                                cont_status = DBG_CONTINUE;
                                CloseHandle(th);
                                break;
                            }
                        }
                        if (th) CloseHandle(th);
                    }
                    XSX_LOG_ERROR("LIVE", "Unhandled breakpoint (int 3) at " + FormatRemoteAddress(mods, addr) +
                                              (reviewed ? " could not be skipped" : " is not a reviewed assertion") + "; passed to the title");
                    DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods, "breakpoint");
                }

                if (ex.dwFirstChance != 0 && code == 0xE06D7363u) {
                    ++cpp_exception_total;
                    if (shm_telemetry) shm_telemetry->cpp_exceptions.fetch_add(1u, std::memory_order_relaxed);
                }
                if (ex.dwFirstChance != 0 && (code == 0x406D1388u || code == 0xE06D7363u)) {
                    if (code == 0xE06D7363u && ex.ExceptionRecord.NumberParameters >= 4u) {
                        const auto throw_base = static_cast<std::uintptr_t>(ex.ExceptionRecord.ExceptionInformation[3]);
                        bool is_benign_sys_cache = false;
                        for (const auto& m : mods) {
                            if (m.base == throw_base && ToLowerAscii(m.name) == "d3dscache.dll") {
                                is_benign_sys_cache = true;
                                break;
                            }
                        }
                        if (is_benign_sys_cache) {
                            cont_status = DBG_EXCEPTION_NOT_HANDLED;
                            break;
                        }
                    }
                    if (code == 0x406D1388u || ++fc_cpp_exceptions > 16u) {
                        cont_status = DBG_EXCEPTION_NOT_HANDLED;
                        break;
                    }
                }

                DumpThreadDiagnostics(pi.hProcess, ev.dwThreadId, addr, code, ex.dwFirstChance, mods);
                if (sample_fatal && ex.dwFirstChance == 0) SampleTitleThreads(pi.hProcess, live_tids, mods);
                if (sample_fatal && ex.dwFirstChance == 0 && code == EXCEPTION_ACCESS_VIOLATION) {
                    WriteRunDump(pi.hProcess, pi.dwProcessId, log_file, "fatal_av",
                                 MiniDumpWithIndirectlyReferencedMemory);
                }
                if (code == 0xE06D7363u) {
                    DumpCppExceptionInfo(pi.hProcess, ex.ExceptionRecord);
                    if (fc_cpp_exceptions <= 16u) {
                        DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods, "C++ exception");
                    }
                }
                if ((code == EXCEPTION_ACCESS_VIOLATION || code == 0xC0000374u) &&
                    ex.dwFirstChance != 0 && av_stack_scans < 2) {
                    ++av_stack_scans;
                    DumpSymbolizedStackScan(pi.hProcess, ev.dwThreadId, mods,
                                            code == 0xC0000374u ? "heap corruption" : "first-chance access violation");
                }
                if (ex.dwFirstChance == 0 && !dred_grace_used && shm_telemetry) {
                    const std::uint32_t dred_st = shm_telemetry->dred_collection_state.load(std::memory_order_acquire);
                    const bool want_wait = (dred_st == 1u) ||
                        ((saw_removing_device || shm_telemetry->device_removed_count.load(std::memory_order_acquire) > 0u) && dred_st != 2u);
                    if (want_wait) {
                        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME, FALSE, ev.dwThreadId);
                        if (th) {
                            if (SuspendThread(th) != static_cast<DWORD>(-1)) {
                                dred_grace_used = true;
                                dred_paused_thread = th;
                                dred_grace_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
                                XSX_LOG_WARN("LIVE", "Pausing second-chance exception briefly up to 3000 ms for in-flight DRED report");
                                cont_status = DBG_CONTINUE;
                                break;
                            }
                            CloseHandle(th);
                        }
                    }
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

    const double total_elapsed_s = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - start_time).count();

    if (timed_out) {
        exit_code = 124;
    }

    if (dred_paused_thread != nullptr) {
        CloseHandle(dred_paused_thread);
        dred_paused_thread = nullptr;
    }
    WaitForSingleObject(pi.hProcess, 2000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (shm_telemetry) {
        xsx::LogTelemetrySummaryOnce(timed_out ? "TIMEOUT_EXIT" : "PROCESS_EXIT", shm_telemetry, total_elapsed_s);
    }
    xsx::CloseTelemetrySharedMemory(shm_handle, shm_telemetry);

    char msg[160]{};
    std::snprintf(msg, sizeof(msg), "First-chance C++ exceptions: %llu (stack scans for the first 16)",
                  static_cast<unsigned long long>(cpp_exception_total));
    XSX_LOG_INFO("LIVE", msg);
    std::snprintf(msg, sizeof(msg), "Controlled process finished with exit_code=%d", exit_code);
    XSX_LOG_INFO("LIVE", msg);
    if (exit_code == kShimOutsideBinExit)
        XSX_LOG_ERROR("LIVE", "The title was stopped because an emulator shim came from outside the launcher's directory");
    if (!timed_out && exit_code == static_cast<int>(xsx::kUnimplementedApiExit))
        XSX_LOG_ERROR("LIVE", "The title reached an unimplemented guest API slot; the ABI line above names it");
    return exit_code;
}

} // namespace xsx::loader
