#include "common/vfs_sandbox.h"
#include "common/audio_endpoint.h"

#include <atomic>
#include <cctype>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <string>
#include <vector>

namespace xsx::vfs {

namespace {

struct VfsConfig {
    std::mutex mutex;
    bool enabled = false;
    std::wstring protected_dir; // kleingeschrieben, ohne abschliessenden Backslash
    std::wstring shim_dir;
    std::wstring sandbox_dir;
};

struct VfsCounters {
    std::atomic<std::uint64_t> read_lookups{0};
    std::atomic<std::uint64_t> redirected_writes{0};
    std::atomic<std::uint64_t> blocked_deletes{0};
    std::atomic<std::uint64_t> console_drive_mappings{0};
    std::atomic<std::uint64_t> dll_redirects{0};
    std::atomic<std::uint64_t> hooked_iat_slots{0};
};

VfsConfig& GetConfig() noexcept {
    static VfsConfig cfg;
    return cfg;
}

VfsCounters& GetCounters() noexcept {
    static VfsCounters c;
    return c;
}

std::wstring ToLowerWide(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

std::string ToLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char ch : s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
    }
    return out;
}

std::wstring NormalizeSlashesAndTrim(std::wstring_view s) {
    std::wstring out(s);
    for (wchar_t& ch : out) {
        if (ch == L'/') ch = L'\\';
    }
    while (!out.empty() && (out.back() == L'\\' || out.back() == L' ')) {
        // Laufwerkswurzel wie C:\ erhalten
        if (out.size() == 3u && out[1] == L':') break;
        out.pop_back();
    }
    return out;
}

std::wstring StripTrailingSlash(std::wstring s) {
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    while (s.size() > 3u && s.back() == L'\\') {
        s.pop_back();
    }
    if (s.size() == 3u && s[1] == L':' && s[2] == L'\\') {
        return s;
    }
    while (!s.empty() && s.back() == L'\\') {
        s.pop_back();
    }
    return s;
}

bool StartsWithInsensitive(std::wstring_view haystack_lower, std::wstring_view prefix_lower) noexcept {
    return haystack_lower.size() >= prefix_lower.size() &&
           haystack_lower.substr(0u, prefix_lower.size()) == prefix_lower;
}

std::wstring Utf8OrAnsiToWide(const char* s) {
    if (!s || !*s) return {};
    int n = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out(static_cast<std::size_t>(n - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, out.data(), n);
    return out;
}

std::wstring GetEnvWide(const wchar_t* name) {
    // PKT-31 (C-08): sized on the heap; title threads can run on small stacks.
    const DWORD needed = GetEnvironmentVariableW(name, nullptr, 0u);
    if (needed == 0u) return {};
    std::wstring value(needed, L'\0');
    const DWORD n = GetEnvironmentVariableW(name, value.data(), needed);
    if (n == 0u || n >= needed) return {};
    value.resize(n);
    return value;
}

void EnsureParentDirectories(const std::wstring& full_path) noexcept {
    std::error_code ec;
    const std::filesystem::path p(full_path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
}

void EnsureDirectoryTree(const std::wstring& dir_path) noexcept {
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dir_path), ec);
}

bool PathExistsRaw(const std::wstring& path) noexcept {
    return ::GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool FileExistsRaw(const std::wstring& path) noexcept {
    const DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0u;
}

std::wstring JoinSubpath(const std::wstring& base, std::wstring_view rel) {
    while (!rel.empty() && (rel.front() == L'\\' || rel.front() == L'/')) {
        rel.remove_prefix(1u);
    }
    std::wstring res = base;
    if (!res.empty() && res.back() != L'\\' && !rel.empty()) {
        res.push_back(L'\\');
    }
    for (wchar_t ch : rel) {
        res.push_back(ch == L'/' ? L'\\' : ch);
    }
    return res;
}

bool TryStripSchemeOrDrive(std::wstring_view lower,
                           std::wstring_view original,
                           std::wstring_view prefix,
                           std::wstring_view& rel_out) noexcept {
    if (lower.size() < prefix.size() || lower.substr(0u, prefix.size()) != prefix) {
        return false;
    }
    rel_out = original.substr(prefix.size());
    while (!rel_out.empty() && (rel_out.front() == L'\\' || rel_out.front() == L'/')) {
        rel_out.remove_prefix(1u);
    }
    return true;
}

std::wstring ResolveVfsPathWithInfo(std::wstring_view raw_path,
                                    bool for_write,
                                    bool& is_inside_protected_out,
                                    std::wstring& protected_counterpart_out) noexcept {
    is_inside_protected_out = false;
    protected_counterpart_out.clear();
    if (raw_path.empty()) return {};

    VfsConfig& cfg = GetConfig();
    bool enabled = false;
    std::wstring prot_dir;
    std::wstring sand_dir;
    {
        std::lock_guard<std::mutex> lock(cfg.mutex);
        enabled = cfg.enabled;
        prot_dir = cfg.protected_dir;
        sand_dir = cfg.sandbox_dir;
    }
    if (!enabled || prot_dir.empty() || sand_dir.empty()) {
        return std::wstring(raw_path);
    }

    std::wstring clean(raw_path);
    for (wchar_t& ch : clean) {
        if (ch == L'/') ch = L'\\';
    }
    const std::wstring clean_lower = ToLowerWide(clean);
    const std::wstring overlay_root = JoinSubpath(sand_dir, L"overlay");
    const std::wstring temp_root = JoinSubpath(sand_dir, L"temp");
    const std::wstring dumps_root = JoinSubpath(sand_dir, L"dumps");

    std::wstring_view rel;
    const wchar_t prot_drv = (prot_dir.size() >= 2u && prot_dir[1] == L':')
                                 ? static_cast<wchar_t>(std::towlower(prot_dir[0]))
                                 : L'\0';
    const wchar_t sand_drv = (sand_dir.size() >= 2u && sand_dir[1] == L':')
                                 ? static_cast<wchar_t>(std::towlower(sand_dir[0]))
                                 : L'\0';
    const auto is_host_drive = [&](std::wstring_view pfx) noexcept {
        return pfx.size() == 2u && pfx[1] == L':' && (pfx[0] == prot_drv || pfx[0] == sand_drv);
    };

    // 1. D:\LocalDumps -> <sandbox>\dumps
    if (TryStripSchemeOrDrive(clean_lower, clean, L"d:\\localdumps", rel) ||
        TryStripSchemeOrDrive(clean_lower, clean, L"d:localdumps", rel)) {
        GetCounters().console_drive_mappings.fetch_add(1, std::memory_order_relaxed);
        const std::wstring dst = JoinSubpath(dumps_root, rel);
        if (for_write) EnsureParentDirectories(dst);
        return dst;
    }

    // 2. Temp / Scratch / Cache / Save Laufwerke & RAGE-Schemata -> <sandbox>\temp
    const wchar_t* const kTempPrefixes[] = {
        L"scratch:", L"shadercache:", L"cache:", L"save:", L"temp:", L"user:", L"t:", L"s:", L"z:"
    };
    for (const wchar_t* pfx : kTempPrefixes) {
        if (!is_host_drive(pfx) && TryStripSchemeOrDrive(clean_lower, clean, pfx, rel)) {
            GetCounters().console_drive_mappings.fetch_add(1, std::memory_order_relaxed);
            const std::wstring dst = JoinSubpath(temp_root, rel);
            if (for_write) EnsureParentDirectories(dst);
            return dst;
        }
    }

    // 3. Virtuelle Spiel-/Archiv-Laufwerke & RAGE-Schemata -> <protected_dir> (Read-Only) / <sandbox>\overlay (CoW)
    const wchar_t* const kGamePrefixes[] = {
        L"game:", L"title:", L"update:", L"common:", L"platform:", L"pack:",
        L"dlc:", L"assets:", L"audio:", L"movies:", L"xg:", L"g:", L"d:"
    };
    for (const wchar_t* pfx : kGamePrefixes) {
        if (!is_host_drive(pfx) && TryStripSchemeOrDrive(clean_lower, clean, pfx, rel)) {
            GetCounters().console_drive_mappings.fetch_add(1, std::memory_order_relaxed);
            is_inside_protected_out = true;
            protected_counterpart_out = JoinSubpath(prot_dir, rel);
            const std::wstring ov = JoinSubpath(overlay_root, rel);
            if (for_write) {
                GetCounters().redirected_writes.fetch_add(1, std::memory_order_relaxed);
                EnsureParentDirectories(ov);
                return ov;
            }
            GetCounters().read_lookups.fetch_add(1, std::memory_order_relaxed);
            if (!rel.empty() && PathExistsRaw(ov)) return ov;
            return protected_counterpart_out;
        }
    }

    // 4. Vollstaendige Pfad-Normalisierung gegen <protected_dir>
    // PKT-31 (C-08): the buffer is sized by a first call and lives on the heap (before: 64 KiB of stack on every
    // title thread that opens a file).
    std::wstring full_path = clean;
    if (const DWORD needed = GetFullPathNameW(clean.c_str(), 0u, nullptr, nullptr); needed > 0u) {
        std::wstring full(needed, L'\0');
        const DWORD full_n = GetFullPathNameW(clean.c_str(), needed, full.data(), nullptr);
        if (full_n > 0u && full_n < needed) {
            full.resize(full_n);
            full_path = std::move(full);
        }
    }
    const std::wstring full_lower = ToLowerWide(StripTrailingSlash(full_path));
    const std::wstring prot_lower = ToLowerWide(StripTrailingSlash(prot_dir));

    bool matches_protected = (full_lower == prot_lower);
    std::wstring rel_from_prot;
    if (!matches_protected && StartsWithInsensitive(full_lower, prot_lower)) {
        if (full_lower.size() > prot_lower.size() && full_lower[prot_lower.size()] == L'\\') {
            matches_protected = true;
            rel_from_prot = full_path.substr(prot_lower.size() + 1u);
        }
    }

    if (matches_protected) {
        is_inside_protected_out = true;
        protected_counterpart_out = full_path;
        const std::wstring ov = JoinSubpath(overlay_root, rel_from_prot);
        if (for_write) {
            GetCounters().redirected_writes.fetch_add(1, std::memory_order_relaxed);
            if (rel_from_prot.empty()) {
                EnsureDirectoryTree(ov);
            } else {
                EnsureParentDirectories(ov);
            }
            return ov;
        }
        GetCounters().read_lookups.fetch_add(1, std::memory_order_relaxed);
        if (!rel_from_prot.empty() && PathExistsRaw(ov)) return ov;
        return full_path;
    }

    return std::wstring(raw_path);
}

void CopyProtectedToOverlayIfNeeded(const std::wstring& protected_src,
                                    const std::wstring& overlay_dst,
                                    DWORD creation_disposition) noexcept {
    if (protected_src.empty() || overlay_dst.empty()) return;
    if (creation_disposition == CREATE_ALWAYS || creation_disposition == TRUNCATE_EXISTING) return;
    if (FileExistsRaw(overlay_dst)) return;
    if (!FileExistsRaw(protected_src)) return;
    EnsureParentDirectories(overlay_dst);
    if (CopyFileW(protected_src.c_str(), overlay_dst.c_str(), TRUE)) {
        const DWORD attr = ::GetFileAttributesW(overlay_dst.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_READONLY) != 0u) {
            SetFileAttributesW(overlay_dst.c_str(), attr & ~FILE_ATTRIBUTE_READONLY);
        }
    }
}

std::wstring MapDynamicDllPath(std::wstring_view raw_lib) {
    if (raw_lib.empty()) return {};
    VfsConfig& cfg = GetConfig();
    bool enabled = false;
    std::wstring shim_dir;
    std::wstring prot_dir;
    {
        std::lock_guard<std::mutex> lock(cfg.mutex);
        enabled = cfg.enabled;
        shim_dir = cfg.shim_dir;
        prot_dir = cfg.protected_dir;
    }
    if (!enabled || shim_dir.empty()) return {};

    std::filesystem::path p(raw_lib);
    const std::wstring fname_lower = ToLowerWide(p.filename().wstring());
    std::wstring target_alias;
    if (fname_lower == L"xboxbvhbuilder.dll") {
        wchar_t force_buf[8]{};
        const bool force_shim =
            (GetEnvironmentVariableW(L"XSX_FORCE_SHIM_BVH", force_buf, 8u) > 0u && force_buf[0] == L'1');
        bool has_real_game_bvh = false;
        if (!force_shim && !prot_dir.empty()) {
            const std::wstring real_bvh = JoinSubpath(prot_dir, L"XboxBvhBuilder.dll");
            WIN32_FILE_ATTRIBUTE_DATA fad{};
            if (GetFileAttributesExW(real_bvh.c_str(), GetFileExInfoStandard, &fad) &&
                (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0u) {
                const std::uint64_t sz = (static_cast<std::uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                has_real_game_bvh = (sz >= 4096ULL);
            }
        }
        if (!has_real_game_bvh) {
            target_alias = L"xsx_bvh.dll";
        }
    } else if (fname_lower == L"amd_fidelityfx_loader_xbox.dll" ||
               fname_lower.find(L"amd_fidelityfx_upscaler_xbox") != std::wstring::npos) {
        target_alias = L"xsx_ffx.dll";
    } else if (fname_lower == L"libhttpclient.gdk.dll") {
        target_alias = L"xsx_http.dll";
    } else if (fname_lower == L"winhttp.dll") {
        target_alias = L"xsx_whp.dll";
    } else if (fname_lower == L"ws2_32.dll") {
        target_alias = L"xsx_ws.dll";
    } else {
        const std::wstring candidate = JoinSubpath(shim_dir, p.filename().wstring());
        if (FileExistsRaw(candidate)) {
            target_alias = p.filename().wstring();
        }
    }

    if (!target_alias.empty()) {
        const std::wstring mapped = JoinSubpath(shim_dir, target_alias);
        if (FileExistsRaw(mapped)) {
            GetCounters().dll_redirects.fetch_add(1, std::memory_order_relaxed);
            XSX_LOG_INFO("VFS", "Redirected LoadLibrary -> " + std::filesystem::path(mapped).string());
            return mapped;
        }
    }

    // Falls Konsolenpfad auf eine Spiel-DLL verweist, aufloesen
    if (!prot_dir.empty()) {
        bool in_prot = false;
        std::wstring prot_src;
        const std::wstring vfs_dll = ResolveVfsPathWithInfo(raw_lib, false, in_prot, prot_src);
        if (in_prot && FileExistsRaw(vfs_dll)) {
            return vfs_dll;
        }
    }
    return {};
}

void HookModuleIfInsideProtectedDir(HMODULE hmod) noexcept {
    if (!hmod) return;
    wchar_t mod_path[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(hmod, mod_path, static_cast<DWORD>(std::size(mod_path)));
    if (len == 0u || len >= std::size(mod_path)) return;

    std::wstring prot_lower;
    {
        std::lock_guard<std::mutex> lock(GetConfig().mutex);
        if (!GetConfig().enabled || GetConfig().protected_dir.empty()) return;
        prot_lower = ToLowerWide(StripTrailingSlash(GetConfig().protected_dir));
    }
    const std::wstring mod_lower = ToLowerWide(std::wstring_view(mod_path, len));
    if (StartsWithInsensitive(mod_lower, prot_lower)) {
        (void)InstallVfsIatHooksOnModule(hmod);
    }
}

// Keep the caller's Win32 error intact while recording optional path diagnostics.
void TracePath(const char* operation, const std::wstring& mapped, bool success) {
    const DWORD error = GetLastError();
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_FILE_OPENS", nullptr, 0) != 0;
    if (enabled) {
        static std::atomic<unsigned> calls{};
        if (calls.fetch_add(1, std::memory_order_relaxed) < 2048) {
            const auto path = std::filesystem::path(mapped).u8string();
            XSX_LOG_INFO("VFS", std::string(operation) + " " + std::string(path.begin(), path.end()) + " win32=" +
                         std::to_string(success ? ERROR_SUCCESS : error));
        }
    }
    SetLastError(error);
}

HANDLE TraceFileOpen(HANDLE handle, const std::wstring& mapped) {
    TracePath("Open", mapped, handle != INVALID_HANDLE_VALUE);
    return handle;
}

// --- IAT Hook Funktionen ---
HANDLE WINAPI Hook_CreateFileW(LPCWSTR lpFileName,
                               DWORD dwDesiredAccess,
                               DWORD dwShareMode,
                               LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                               DWORD dwCreationDisposition,
                               DWORD dwFlagsAndAttributes,
                               HANDLE hTemplateFile) {
    if (!lpFileName) {
        return ::CreateFileW(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }
    const bool wants_write =
        (dwDesiredAccess & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA |
                            FILE_WRITE_ATTRIBUTES | DELETE)) != 0u ||
        (dwCreationDisposition != OPEN_EXISTING);

    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, wants_write, in_prot, prot_src);
    if (wants_write && in_prot) {
        CopyProtectedToOverlayIfNeeded(prot_src, mapped, dwCreationDisposition);
    }
    return TraceFileOpen(::CreateFileW(mapped.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                       dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile), mapped);
}

HANDLE WINAPI Hook_CreateFileA(LPCSTR lpFileName,
                               DWORD dwDesiredAccess,
                               DWORD dwShareMode,
                               LPSECURITY_ATTRIBUTES lpSecurityAttributes,
                               DWORD dwCreationDisposition,
                               DWORD dwFlagsAndAttributes,
                               HANDLE hTemplateFile) {
    if (!lpFileName) {
        return ::CreateFileA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                             dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }
    const std::wstring wpath = Utf8OrAnsiToWide(lpFileName);
    return Hook_CreateFileW(wpath.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                            dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

HANDLE WINAPI Hook_CreateFile2(LPCWSTR lpFileName,
                               DWORD dwDesiredAccess,
                               DWORD dwShareMode,
                               DWORD dwCreationDisposition,
                               LPCREATEFILE2_EXTENDED_PARAMETERS pCreateExParams) {
    if (!lpFileName) {
        return ::CreateFile2(lpFileName, dwDesiredAccess, dwShareMode, dwCreationDisposition, pCreateExParams);
    }
    const bool wants_write =
        (dwDesiredAccess & (GENERIC_WRITE | GENERIC_ALL | FILE_WRITE_DATA | FILE_APPEND_DATA |
                            FILE_WRITE_ATTRIBUTES | DELETE)) != 0u ||
        (dwCreationDisposition != OPEN_EXISTING);

    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, wants_write, in_prot, prot_src);
    if (wants_write && in_prot) {
        CopyProtectedToOverlayIfNeeded(prot_src, mapped, dwCreationDisposition);
    }
    return TraceFileOpen(::CreateFile2(mapped.c_str(), dwDesiredAccess, dwShareMode, dwCreationDisposition, pCreateExParams), mapped);
}

DWORD WINAPI Hook_GetFileAttributesW(LPCWSTR lpFileName) {
    if (!lpFileName) return INVALID_FILE_ATTRIBUTES;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, false, in_prot, prot_src);
    const auto attributes = ::GetFileAttributesW(mapped.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) TracePath("Attributes", mapped, false);
    return attributes;
}

DWORD WINAPI Hook_GetFileAttributesA(LPCSTR lpFileName) {
    if (!lpFileName) return INVALID_FILE_ATTRIBUTES;
    const std::wstring wpath = Utf8OrAnsiToWide(lpFileName);
    return Hook_GetFileAttributesW(wpath.c_str());
}

BOOL WINAPI Hook_GetFileAttributesExW(LPCWSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation) {
    if (!lpFileName) return FALSE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, false, in_prot, prot_src);
    const auto ok = ::GetFileAttributesExW(mapped.c_str(), fInfoLevelId, lpFileInformation);
    if (!ok) TracePath("AttributesEx", mapped, false);
    return ok;
}

BOOL WINAPI Hook_GetFileAttributesExA(LPCSTR lpFileName, GET_FILEEX_INFO_LEVELS fInfoLevelId, LPVOID lpFileInformation) {
    if (!lpFileName) return FALSE;
    const std::wstring wpath = Utf8OrAnsiToWide(lpFileName);
    return Hook_GetFileAttributesExW(wpath.c_str(), fInfoLevelId, lpFileInformation);
}

HANDLE WINAPI Hook_FindFirstFileW(LPCWSTR lpFileName, LPWIN32_FIND_DATAW lpFindFileData) {
    if (!lpFileName) return INVALID_HANDLE_VALUE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, false, in_prot, prot_src);
    const auto handle = ::FindFirstFileW(mapped.c_str(), lpFindFileData);
    if (handle == INVALID_HANDLE_VALUE) TracePath("Find", mapped, false);
    return handle;
}

HANDLE WINAPI Hook_FindFirstFileExW(LPCWSTR lpFileName,
                                    FINDEX_INFO_LEVELS fInfoLevelId,
                                    LPVOID lpFindFileData,
                                    FINDEX_SEARCH_OPS fSearchOp,
                                    LPVOID lpSearchFilter,
                                    DWORD dwAdditionalFlags) {
    if (!lpFileName) return INVALID_HANDLE_VALUE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, false, in_prot, prot_src);
    const auto handle = ::FindFirstFileExW(mapped.c_str(), fInfoLevelId, lpFindFileData, fSearchOp, lpSearchFilter, dwAdditionalFlags);
    if (handle == INVALID_HANDLE_VALUE) TracePath("FindEx", mapped, false);
    return handle;
}

HANDLE WINAPI Hook_FindFirstFileA(LPCSTR lpFileName, LPWIN32_FIND_DATAA lpFindFileData) {
    if (!lpFileName) return INVALID_HANDLE_VALUE;
    const std::wstring wpath = Utf8OrAnsiToWide(lpFileName);
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(wpath, false, in_prot, prot_src);
    const int n = WideCharToMultiByte(CP_ACP, 0, mapped.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return ::FindFirstFileA(lpFileName, lpFindFileData);
    std::string amapped(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_ACP, 0, mapped.c_str(), -1, amapped.data(), n, nullptr, nullptr);
    const auto handle = ::FindFirstFileA(amapped.c_str(), lpFindFileData);
    if (handle == INVALID_HANDLE_VALUE) TracePath("Find", mapped, false);
    return handle;
}

DWORD WINAPI Hook_GetFullPathNameW(LPCWSTR lpFileName, DWORD nBufferLength, LPWSTR lpBuffer, LPWSTR* lpFilePart) {
    if (!lpFileName) return ::GetFullPathNameW(lpFileName, nBufferLength, lpBuffer, lpFilePart);
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, false, in_prot, prot_src);
    return ::GetFullPathNameW(mapped.c_str(), nBufferLength, lpBuffer, lpFilePart);
}

BOOL WINAPI Hook_CreateDirectoryW(LPCWSTR lpPathName, LPSECURITY_ATTRIBUTES lpSecurityAttributes) {
    if (!lpPathName) return FALSE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpPathName, true, in_prot, prot_src);
    if (in_prot) EnsureParentDirectories(mapped);
    return ::CreateDirectoryW(mapped.c_str(), lpSecurityAttributes);
}

BOOL WINAPI Hook_RemoveDirectoryW(LPCWSTR lpPathName) {
    if (!lpPathName) return FALSE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpPathName, true, in_prot, prot_src);
    if (in_prot && ::GetFileAttributesW(mapped.c_str()) == INVALID_FILE_ATTRIBUTES) {
        GetCounters().blocked_deletes.fetch_add(1, std::memory_order_relaxed);
        return TRUE;
    }
    return ::RemoveDirectoryW(mapped.c_str());
}

BOOL WINAPI Hook_DeleteFileW(LPCWSTR lpFileName) {
    if (!lpFileName) return FALSE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, true, in_prot, prot_src);
    if (in_prot) {
        GetCounters().blocked_deletes.fetch_add(1, std::memory_order_relaxed);
        if (FileExistsRaw(mapped)) {
            return ::DeleteFileW(mapped.c_str());
        }
        return TRUE; // Loeschen im geschuetzten Verzeichnis nur virtuell bestaetigen
    }
    return ::DeleteFileW(mapped.c_str());
}

BOOL WINAPI Hook_MoveFileExW(LPCWSTR lpExistingFileName, LPCWSTR lpNewFileName, DWORD dwFlags) {
    if (!lpExistingFileName || !lpNewFileName) return FALSE;
    bool in_prot_src = false, in_prot_dst = false;
    std::wstring ps_src, ps_dst;
    const std::wstring src = ResolveVfsPathWithInfo(lpExistingFileName, false, in_prot_src, ps_src);
    const std::wstring dst = ResolveVfsPathWithInfo(lpNewFileName, true, in_prot_dst, ps_dst);
    if (in_prot_src) {
        EnsureParentDirectories(dst);
        return ::CopyFileW(src.c_str(), dst.c_str(), (dwFlags & MOVEFILE_REPLACE_EXISTING) == 0u);
    }
    return ::MoveFileExW(src.c_str(), dst.c_str(), dwFlags);
}

BOOL WINAPI Hook_SetFileAttributesW(LPCWSTR lpFileName, DWORD dwFileAttributes) {
    if (!lpFileName) return FALSE;
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpFileName, true, in_prot, prot_src);
    if (in_prot && !FileExistsRaw(mapped)) {
        CopyProtectedToOverlayIfNeeded(prot_src, mapped, OPEN_EXISTING);
    }
    return ::SetFileAttributesW(mapped.c_str(), dwFileAttributes);
}

BOOL WINAPI Hook_GetDiskFreeSpaceExW(LPCWSTR lpDirectoryName,
                                      PULARGE_INTEGER lpFreeBytesAvailableToCaller,
                                      PULARGE_INTEGER lpTotalNumberOfBytes,
                                      PULARGE_INTEGER lpTotalNumberOfFreeBytes) {
    if (!lpDirectoryName) {
        return ::GetDiskFreeSpaceExW(lpDirectoryName, lpFreeBytesAvailableToCaller,
                                     lpTotalNumberOfBytes, lpTotalNumberOfFreeBytes);
    }
    bool in_prot = false;
    std::wstring prot_src;
    const std::wstring mapped = ResolveVfsPathWithInfo(lpDirectoryName, false, in_prot, prot_src);
    return ::GetDiskFreeSpaceExW(mapped.c_str(), lpFreeBytesAvailableToCaller,
                                 lpTotalNumberOfBytes, lpTotalNumberOfFreeBytes);
}

HMODULE WINAPI Hook_LoadLibraryExW(LPCWSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    const std::wstring mapped = lpLibFileName ? MapDynamicDllPath(lpLibFileName) : std::wstring{};
    LPCWSTR target = mapped.empty() ? lpLibFileName : mapped.c_str();
    HMODULE hmod = ::LoadLibraryExW(target, hFile, dwFlags);
    if (hmod) HookModuleIfInsideProtectedDir(hmod);
    return hmod;
}

HMODULE WINAPI Hook_LoadLibraryW(LPCWSTR lpLibFileName) {
    return Hook_LoadLibraryExW(lpLibFileName, nullptr, 0u);
}

HMODULE WINAPI Hook_LoadLibraryExA(LPCSTR lpLibFileName, HANDLE hFile, DWORD dwFlags) {
    const std::wstring wname = Utf8OrAnsiToWide(lpLibFileName);
    const std::wstring mapped = !wname.empty() ? MapDynamicDllPath(wname) : std::wstring{};
    HMODULE hmod = !mapped.empty() ? ::LoadLibraryExW(mapped.c_str(), hFile, dwFlags)
                                   : ::LoadLibraryExA(lpLibFileName, hFile, dwFlags);
    if (hmod) HookModuleIfInsideProtectedDir(hmod);
    return hmod;
}

HMODULE WINAPI Hook_LoadLibraryA(LPCSTR lpLibFileName) {
    return Hook_LoadLibraryExA(lpLibFileName, nullptr, 0u);
}

int __cdecl Hook_CrtRemove(const char* path) {
    if (!path) return -1;
    const std::wstring wpath = Utf8OrAnsiToWide(path);
    return Hook_DeleteFileW(wpath.c_str()) ? 0 : -1;
}

struct IatHookEntry {
    const char* name;
    const void* fn;
};

const void* LookupVfsHook(const char* name) noexcept {
    if (!name) return nullptr;
    static const IatHookEntry kIatHooks[] = {
        {"createfilew",         reinterpret_cast<const void*>(&Hook_CreateFileW)},
        {"createfilea",         reinterpret_cast<const void*>(&Hook_CreateFileA)},
        {"createfile2",         reinterpret_cast<const void*>(&Hook_CreateFile2)},
        {"getfileattributesw",  reinterpret_cast<const void*>(&Hook_GetFileAttributesW)},
        {"getfileattributesa",  reinterpret_cast<const void*>(&Hook_GetFileAttributesA)},
        {"getfileattributesexw",reinterpret_cast<const void*>(&Hook_GetFileAttributesExW)},
        {"getfileattributesexa",reinterpret_cast<const void*>(&Hook_GetFileAttributesExA)},
        {"findfirstfilew",      reinterpret_cast<const void*>(&Hook_FindFirstFileW)},
        {"findfirstfileexw",    reinterpret_cast<const void*>(&Hook_FindFirstFileExW)},
        {"findfirstfilea",      reinterpret_cast<const void*>(&Hook_FindFirstFileA)},
        {"getfullpathnamew",    reinterpret_cast<const void*>(&Hook_GetFullPathNameW)},
        {"createdirectoryw",    reinterpret_cast<const void*>(&Hook_CreateDirectoryW)},
        {"removedirectoryw",    reinterpret_cast<const void*>(&Hook_RemoveDirectoryW)},
        {"deletefilew",         reinterpret_cast<const void*>(&Hook_DeleteFileW)},
        {"movefileexw",         reinterpret_cast<const void*>(&Hook_MoveFileExW)},
        {"setfileattributesw",  reinterpret_cast<const void*>(&Hook_SetFileAttributesW)},
        {"getdiskfreespaceexw", reinterpret_cast<const void*>(&Hook_GetDiskFreeSpaceExW)},
        {"cocreateinstance",    reinterpret_cast<const void*>(&xsx::audio::AudioCoCreateInstance)},
        {"loadlibraryw",        reinterpret_cast<const void*>(&Hook_LoadLibraryW)},
        {"loadlibrarya",        reinterpret_cast<const void*>(&Hook_LoadLibraryA)},
        {"loadlibraryexw",      reinterpret_cast<const void*>(&Hook_LoadLibraryExW)},
        {"loadlibraryexa",      reinterpret_cast<const void*>(&Hook_LoadLibraryExA)},
        {"remove",              reinterpret_cast<const void*>(&Hook_CrtRemove)},
    };
    const std::string lower = ToLowerAscii(name);
    for (const auto& entry : kIatHooks) {
        if (lower == entry.name) return entry.fn;
    }
    return nullptr;
}

} // namespace

XSX_CORE_API void ConfigureVfs(const std::filesystem::path& protected_game_dir,
                               const std::filesystem::path& shim_dir,
                               const std::filesystem::path& sandbox_dir) noexcept {
    const std::wstring prot = StripTrailingSlash(protected_game_dir.wstring());
    const std::wstring shim = StripTrailingSlash(shim_dir.wstring());
    const std::wstring sand = StripTrailingSlash(sandbox_dir.wstring());

    EnsureDirectoryTree(JoinSubpath(sand, L"overlay"));
    EnsureDirectoryTree(JoinSubpath(sand, L"temp"));
    EnsureDirectoryTree(JoinSubpath(sand, L"dumps"));

    auto& cfg = GetConfig();
    std::lock_guard<std::mutex> lock(cfg.mutex);
    cfg.protected_dir = prot;
    cfg.shim_dir = shim;
    cfg.sandbox_dir = sand;
    cfg.enabled = !prot.empty() && !sand.empty();
}

XSX_CORE_API void InitializeVfsFromEnvironment() noexcept {
    const std::wstring prot = GetEnvWide(L"XSX_PROTECTED_DIR");
    const std::wstring shim = GetEnvWide(L"XSX_SHIM_DIR");
    const std::wstring sand = GetEnvWide(L"XSX_SANDBOX_DIR");
    if (prot.empty() || sand.empty()) {
        return;
    }
    ConfigureVfs(prot, shim, sand);
    const std::size_t patched = InstallVfsIatHooksOnProcess();
    XSX_LOG_INFO("VFS",
                 "Initialized VFS write-guard sandbox (patched_iat_slots=" + std::to_string(patched) +
                     ", protected=" + std::filesystem::path(prot).string() +
                     ", sandbox=" + std::filesystem::path(sand).string() + ")");
}

XSX_CORE_API std::wstring ResolveVfsPath(std::wstring_view raw_path, bool for_write) noexcept {
    bool in_prot = false;
    std::wstring prot_src;
    return ResolveVfsPathWithInfo(raw_path, for_write, in_prot, prot_src);
}

XSX_CORE_API std::size_t InstallVfsIatHooksOnModule(HMODULE module) noexcept {
    if (!module) return 0u;
    const auto* base = reinterpret_cast<const std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0u;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return 0u;
    }

    const auto& imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (imp_dir.VirtualAddress == 0u || imp_dir.Size == 0u) return 0u;

    std::size_t count = 0u;
    const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + imp_dir.VirtualAddress);
    for (; desc->Name != 0u && desc->FirstThunk != 0u; ++desc) {
        if (desc->OriginalFirstThunk == 0u) continue;
        const auto* orig_thunk = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc->OriginalFirstThunk);
        auto* iat_thunk = reinterpret_cast<IMAGE_THUNK_DATA64*>(const_cast<std::uint8_t*>(base) + desc->FirstThunk);

        for (std::size_t i = 0; orig_thunk[i].u1.AddressOfData != 0u; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(orig_thunk[i].u1.Ordinal)) continue;
            const auto* imp_by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                base + (orig_thunk[i].u1.AddressOfData & 0x7FFFFFFFULL));
            const void* replacement = LookupVfsHook(reinterpret_cast<const char*>(imp_by_name->Name));
            if (!replacement) continue;

            const auto new_addr = reinterpret_cast<ULONGLONG>(replacement);
            if (iat_thunk[i].u1.Function == new_addr) continue;

            DWORD old_prot = 0u;
            if (VirtualProtect(&iat_thunk[i].u1.Function, sizeof(ULONGLONG), PAGE_READWRITE, &old_prot)) {
                iat_thunk[i].u1.Function = new_addr;
                DWORD dummy = 0u;
                VirtualProtect(&iat_thunk[i].u1.Function, sizeof(ULONGLONG), old_prot, &dummy);
                ++count;
            }
        }
    }
    GetCounters().hooked_iat_slots.fetch_add(count, std::memory_order_relaxed);
    return count;
}

XSX_CORE_API std::size_t InstallVfsIatHooksOnProcess() noexcept {
    std::size_t total = InstallVfsIatHooksOnModule(GetModuleHandleW(nullptr));

    std::wstring prot_lower;
    {
        std::lock_guard<std::mutex> lock(GetConfig().mutex);
        if (!GetConfig().protected_dir.empty()) {
            prot_lower = ToLowerWide(StripTrailingSlash(GetConfig().protected_dir));
        }
    }
    if (prot_lower.empty()) return total;

    HMODULE h_k32 = GetModuleHandleW(L"kernel32.dll");
    using PfnEnumMods = BOOL(WINAPI*)(HANDLE, HMODULE*, DWORD, LPDWORD);
    auto pEnum = h_k32 ? reinterpret_cast<PfnEnumMods>(GetProcAddress(h_k32, "K32EnumProcessModules")) : nullptr;
    if (pEnum) {
        HMODULE mods[512]{};
        DWORD needed = 0u;
        if (pEnum(GetCurrentProcess(), mods, sizeof(mods), &needed)) {
            const DWORD n = (std::min<DWORD>)(static_cast<DWORD>(std::size(mods)), needed / sizeof(HMODULE));
            for (DWORD i = 0; i < n; ++i) {
                if (!mods[i] || mods[i] == GetModuleHandleW(nullptr)) continue;
                wchar_t path[MAX_PATH * 2]{};
                const DWORD len = GetModuleFileNameW(mods[i], path, static_cast<DWORD>(std::size(path)));
                if (len > 0u && len < std::size(path) &&
                    StartsWithInsensitive(ToLowerWide(std::wstring_view(path, len)), prot_lower)) {
                    total += InstallVfsIatHooksOnModule(mods[i]);
                }
            }
        }
    }
    return total;
}

XSX_CORE_API void GetVfsTelemetry(XsxVfsTelemetry* out) noexcept {
    if (!out) return;
    const auto& c = GetCounters();
    out->read_lookups = c.read_lookups.load(std::memory_order_relaxed);
    out->redirected_writes = c.redirected_writes.load(std::memory_order_relaxed);
    out->blocked_deletes = c.blocked_deletes.load(std::memory_order_relaxed);
    out->console_drive_mappings = c.console_drive_mappings.load(std::memory_order_relaxed);
    out->dll_redirects = c.dll_redirects.load(std::memory_order_relaxed);
    out->hooked_iat_slots = c.hooked_iat_slots.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(GetConfig().mutex);
    out->enabled = GetConfig().enabled ? 1u : 0u;
}

} // namespace xsx::vfs
