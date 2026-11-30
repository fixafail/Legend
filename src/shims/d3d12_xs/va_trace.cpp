#include "shims/d3d12_xs/va_trace.h"

#include "common/logger.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// PKT-41 (DEC-221): diagnosis only (XSX_TRACE_VIRTUAL_ALLOC=1). See va_trace.h.
namespace xsx::d3d {
namespace {

constexpr SIZE_T kTrackFrom = 256u * 1024u;  // smaller blocks are not tracked (cost, and they are not the question)

using PFN_VirtualAlloc = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using PFN_VirtualAllocEx = LPVOID(WINAPI*)(HANDLE, LPVOID, SIZE_T, DWORD, DWORD);
using PFN_VirtualAlloc2 = PVOID(WINAPI*)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, MEM_EXTENDED_PARAMETER*, ULONG);
using PFN_VirtualFree = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);
using PFN_VirtualFreeEx = BOOL(WINAPI*)(HANDLE, LPVOID, SIZE_T, DWORD);
using PFN_NtAlloc = LONG(NTAPI*)(HANDLE, PVOID*, ULONG_PTR, PSIZE_T, ULONG, ULONG);
using PFN_NtFree = LONG(NTAPI*)(HANDLE, PVOID*, PSIZE_T, ULONG);
using PFN_HeapAlloc = LPVOID(WINAPI*)(HANDLE, DWORD, SIZE_T);
using PFN_HeapFree = BOOLEAN(WINAPI*)(HANDLE, DWORD, LPVOID);  // RtlFreeHeap returns BOOLEAN
using PFN_HeapReAlloc = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);

PFN_VirtualAlloc g_va = nullptr;
PFN_VirtualAllocEx g_vaex = nullptr;
PFN_VirtualAlloc2 g_va2 = nullptr;
PFN_VirtualFree g_vf = nullptr;
PFN_VirtualFreeEx g_vfex = nullptr;
PFN_NtAlloc g_ntalloc = nullptr;
PFN_NtFree g_ntfree = nullptr;
PFN_HeapAlloc g_heapalloc = nullptr;
PFN_HeapFree g_heapfree = nullptr;
PFN_HeapReAlloc g_heaprealloc = nullptr;

thread_local bool t_busy = false;  // the bookkeeping itself allocates; those calls pass straight through

struct Live {
    std::uintptr_t owner;  // HMODULE of the attributed module
    SIZE_T bytes;
    bool heap;
};
SRWLOCK g_lock = SRWLOCK_INIT;
std::unordered_map<std::uintptr_t, Live>* g_live = nullptr;  // address -> allocation
std::unordered_set<std::uintptr_t>* g_patched = nullptr;     // module bases whose imports are rebound

bool IsSystemModule(HMODULE m) {
    wchar_t path[MAX_PATH]{};
    if (!GetModuleFileNameW(m, path, MAX_PATH)) return true;
    const wchar_t* name = std::wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    static const wchar_t* const kSystem[] = {L"ntdll.dll", L"kernel32.dll", L"kernelbase.dll", L"ucrtbase.dll",
                                             L"msvcp140.dll", L"vcruntime140.dll", L"vcruntime140_1.dll",
                                             L"msvcp140_1.dll", L"msvcp140_2.dll"};
    for (const auto* s : kSystem)
        if (_wcsicmp(name, s) == 0) return true;
    return false;
}

// The first module on the stack that is not a runtime or system DLL asked for the memory.
std::uintptr_t Attribute() {
    void* frames[16]{};
    const USHORT n = RtlCaptureStackBackTrace(2, 16, frames, nullptr);
    std::uintptr_t first = 0;
    for (USHORT i = 0; i < n; ++i) {
        HMODULE m = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCWSTR>(frames[i]), &m) || !m)
            continue;
        if (!first) first = reinterpret_cast<std::uintptr_t>(m);
        if (!IsSystemModule(m)) return reinterpret_cast<std::uintptr_t>(m);
    }
    return first;
}

void Note(void* address, SIZE_T bytes, bool heap) {
    if (!address || bytes < kTrackFrom || t_busy) return;
    t_busy = true;
    const auto owner = Attribute();
    AcquireSRWLockExclusive(&g_lock);
    try {
        (*g_live)[reinterpret_cast<std::uintptr_t>(address)] = {owner, bytes, heap};
    } catch (...) {
    }
    ReleaseSRWLockExclusive(&g_lock);
    t_busy = false;
}

void Forget(void* address) {
    if (!address || t_busy) return;
    t_busy = true;
    AcquireSRWLockExclusive(&g_lock);
    g_live->erase(reinterpret_cast<std::uintptr_t>(address));
    ReleaseSRWLockExclusive(&g_lock);
    t_busy = false;
}

LPVOID WINAPI HookVirtualAlloc(LPVOID a, SIZE_T s, DWORD t, DWORD p) {
    LPVOID r = g_va(a, s, t, p);
    if (r && (t & MEM_COMMIT)) Note(r, s, false);
    return r;
}
LPVOID WINAPI HookVirtualAllocEx(HANDLE h, LPVOID a, SIZE_T s, DWORD t, DWORD p) {
    LPVOID r = g_vaex(h, a, s, t, p);
    if (r && (t & MEM_COMMIT) && (h == GetCurrentProcess() || GetProcessId(h) == GetCurrentProcessId())) Note(r, s, false);
    return r;
}
PVOID WINAPI HookVirtualAlloc2(HANDLE h, PVOID a, SIZE_T s, ULONG t, ULONG p, MEM_EXTENDED_PARAMETER* e, ULONG n) {
    PVOID r = g_va2(h, a, s, t, p, e, n);
    if (r && (t & MEM_COMMIT) && (!h || h == GetCurrentProcess())) Note(r, s, false);
    return r;
}
BOOL WINAPI HookVirtualFree(LPVOID a, SIZE_T s, DWORD t) {
    if (t & MEM_RELEASE) Forget(a);
    return g_vf(a, s, t);
}
BOOL WINAPI HookVirtualFreeEx(HANDLE h, LPVOID a, SIZE_T s, DWORD t) {
    if ((t & MEM_RELEASE) && (h == GetCurrentProcess())) Forget(a);
    return g_vfex(h, a, s, t);
}
LONG NTAPI HookNtAlloc(HANDLE h, PVOID* a, ULONG_PTR z, PSIZE_T s, ULONG t, ULONG p) {
    const LONG st = g_ntalloc(h, a, z, s, t, p);
    if (st >= 0 && a && s && (t & MEM_COMMIT) && h == GetCurrentProcess()) Note(*a, *s, false);
    return st;
}
LONG NTAPI HookNtFree(HANDLE h, PVOID* a, PSIZE_T s, ULONG t) {
    if (a && (t & MEM_RELEASE) && h == GetCurrentProcess()) Forget(*a);
    return g_ntfree(h, a, s, t);
}
LPVOID WINAPI HookHeapAlloc(HANDLE h, DWORD f, SIZE_T s) {
    LPVOID r = g_heapalloc(h, f, s);
    if (r) Note(r, s, true);
    return r;
}
BOOL WINAPI HookHeapFree(HANDLE h, DWORD f, LPVOID p) {
    Forget(p);
    return g_heapfree(h, f, p) ? TRUE : FALSE;
}
LPVOID WINAPI HookHeapReAlloc(HANDLE h, DWORD f, LPVOID p, SIZE_T s) {
    LPVOID r = g_heaprealloc(h, f, p, s);
    if (r) {
        Forget(p);
        Note(r, s, true);
    }
    return r;
}

struct Target {
    const char* name;
    void* hook;
};
const Target kTargets[] = {
    {"VirtualAlloc", reinterpret_cast<void*>(&HookVirtualAlloc)},
    {"VirtualAllocEx", reinterpret_cast<void*>(&HookVirtualAllocEx)},
    {"VirtualAlloc2", reinterpret_cast<void*>(&HookVirtualAlloc2)},
    {"VirtualFree", reinterpret_cast<void*>(&HookVirtualFree)},
    {"VirtualFreeEx", reinterpret_cast<void*>(&HookVirtualFreeEx)},
    {"NtAllocateVirtualMemory", reinterpret_cast<void*>(&HookNtAlloc)},
    {"NtFreeVirtualMemory", reinterpret_cast<void*>(&HookNtFree)},
    {"HeapAlloc", reinterpret_cast<void*>(&HookHeapAlloc)},
    {"RtlAllocateHeap", reinterpret_cast<void*>(&HookHeapAlloc)},
    {"HeapFree", reinterpret_cast<void*>(&HookHeapFree)},
    {"RtlFreeHeap", reinterpret_cast<void*>(&HookHeapFree)},
    {"HeapReAlloc", reinterpret_cast<void*>(&HookHeapReAlloc)},
    {"RtlReAllocateHeap", reinterpret_cast<void*>(&HookHeapReAlloc)},
};

// Rebinds the named imports of one module; ucrtbase and the C++ runtimes are patched too, so malloc/new reach the
// heap hooks (their callers are found on the stack). kernel32, kernelbase and ntdll stay untouched: their internal
// calls would count every allocation twice.
std::uint32_t PatchModule(HMODULE m) {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* name = std::wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    if (_wcsicmp(name, L"ntdll.dll") == 0 || _wcsicmp(name, L"kernel32.dll") == 0 || _wcsicmp(name, L"kernelbase.dll") == 0)
        return 0;
    auto* base = reinterpret_cast<std::uint8_t*>(m);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return 0;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return 0;
    std::uint32_t patched = 0;
    for (auto* imp = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); imp->Name; ++imp) {
        if (!imp->OriginalFirstThunk) continue;
        const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + imp->OriginalFirstThunk);
        auto* slots = reinterpret_cast<IMAGE_THUNK_DATA64*>(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++slots) {
            if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal)) continue;
            const auto* by_name = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
            for (const auto& t : kTargets) {
                if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), t.name) != 0) continue;
                if (slots->u1.Function == reinterpret_cast<ULONGLONG>(t.hook)) break;
                DWORD old = 0;
                if (VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), PAGE_READWRITE, &old)) {
                    slots->u1.Function = reinterpret_cast<ULONGLONG>(t.hook);
                    VirtualProtect(&slots->u1.Function, sizeof(slots->u1.Function), old, &old);
                    ++patched;
                }
                break;
            }
        }
    }
    return patched;
}

std::uint32_t PatchNewModules() {
    std::uint32_t total = 0;
    const HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    for (BOOL ok = Module32FirstW(snap, &me); ok; ok = Module32NextW(snap, &me)) {
        const auto b = reinterpret_cast<std::uintptr_t>(me.hModule);
        if (g_patched->contains(b)) continue;
        g_patched->insert(b);
        total += PatchModule(me.hModule);
    }
    CloseHandle(snap);
    return total;
}

void Report() {
    struct Row {
        std::uintptr_t owner;
        unsigned long long bytes = 0, count = 0, mib_blocks = 0, heap_bytes = 0;
    };
    std::vector<Row> rows;
    t_busy = true;
    AcquireSRWLockShared(&g_lock);
    std::unordered_map<std::uintptr_t, Row> by;
    for (const auto& [addr, l] : *g_live) {
        auto& r = by[l.owner];
        r.owner = l.owner;
        r.bytes += l.bytes;
        ++r.count;
        if (l.bytes >= (1u << 20)) ++r.mib_blocks;
        if (l.heap) r.heap_bytes += l.bytes;
    }
    ReleaseSRWLockShared(&g_lock);
    for (auto& [k, r] : by) rows.push_back(r);
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.bytes > b.bytes; });
    std::string line = "Committed memory by module (blocks >= 256 KiB, live):";
    for (std::size_t i = 0; i < rows.size() && i < 8; ++i) {
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(reinterpret_cast<HMODULE>(rows[i].owner), path, MAX_PATH);
        const wchar_t* name = std::wcsrchr(path, L'\\');
        name = name ? name + 1 : path;
        char buf[256]{};
        std::snprintf(buf, sizeof(buf), " | %ls %.0f MiB (%llu blocks, %llu >= 1 MiB, heap %.0f MiB)", name,
                      rows[i].bytes / 1048576.0, rows[i].count, rows[i].mib_blocks, rows[i].heap_bytes / 1048576.0);
        line += buf;
    }
    XSX_LOG_INFO("d3d12_xs.dll", line);
    t_busy = false;
}

}  // namespace

unsigned long long VaTraceModuleLiveBytes(const wchar_t* module_name) noexcept {
    if (!g_live || !module_name) return 0;
    const auto owner = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(module_name));
    if (!owner) return 0;
    unsigned long long bytes = 0;
    AcquireSRWLockShared(&g_lock);
    for (const auto& [addr, l] : *g_live)
        if (l.owner == owner) bytes += l.bytes;
    ReleaseSRWLockShared(&g_lock);
    return bytes;
}

void InstallVirtualAllocTraceFromEnvironment() noexcept {
    static std::atomic<bool> done{false};
    if (done.exchange(true)) return;
    wchar_t v[4]{};
    if (GetEnvironmentVariableW(L"XSX_TRACE_VIRTUAL_ALLOC", v, 4) != 1 || v[0] != L'1') return;
    const HMODULE kb = GetModuleHandleW(L"kernelbase.dll");
    const HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    if (!kb || !nt) return;
    g_va = reinterpret_cast<PFN_VirtualAlloc>(GetProcAddress(kb, "VirtualAlloc"));
    g_vaex = reinterpret_cast<PFN_VirtualAllocEx>(GetProcAddress(kb, "VirtualAllocEx"));
    g_va2 = reinterpret_cast<PFN_VirtualAlloc2>(GetProcAddress(kb, "VirtualAlloc2"));
    g_vf = reinterpret_cast<PFN_VirtualFree>(GetProcAddress(kb, "VirtualFree"));
    g_vfex = reinterpret_cast<PFN_VirtualFreeEx>(GetProcAddress(kb, "VirtualFreeEx"));
    g_ntalloc = reinterpret_cast<PFN_NtAlloc>(GetProcAddress(nt, "NtAllocateVirtualMemory"));
    g_ntfree = reinterpret_cast<PFN_NtFree>(GetProcAddress(nt, "NtFreeVirtualMemory"));
    g_heapalloc = reinterpret_cast<PFN_HeapAlloc>(GetProcAddress(nt, "RtlAllocateHeap"));
    g_heapfree = reinterpret_cast<PFN_HeapFree>(GetProcAddress(nt, "RtlFreeHeap"));
    g_heaprealloc = reinterpret_cast<PFN_HeapReAlloc>(GetProcAddress(nt, "RtlReAllocateHeap"));
    if (!g_va || !g_vaex || !g_va2 || !g_vf || !g_vfex || !g_ntalloc || !g_ntfree || !g_heapalloc || !g_heapfree ||
        !g_heaprealloc)
        return;
    t_busy = true;
    g_live = new std::unordered_map<std::uintptr_t, Live>();
    g_live->reserve(1u << 16);
    g_patched = new std::unordered_set<std::uintptr_t>();
    const auto patched = PatchNewModules();
    t_busy = false;
    XSX_LOG_INFO("d3d12_xs.dll", "XSX_TRACE_VIRTUAL_ALLOC=1: " + std::to_string(patched) +
                                     " memory imports rebound; committed blocks >= 256 KiB are attributed per module");
    std::thread([] {
        for (;;) {
            Sleep(10000);
            t_busy = true;
            const auto more = PatchNewModules();
            t_busy = false;
            if (more) XSX_LOG_INFO("d3d12_xs.dll", "XSX_TRACE_VIRTUAL_ALLOC: " + std::to_string(more) + " more imports rebound");
            Report();
        }
    }).detach();
}

}  // namespace xsx::d3d
