#include "common/logger.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>

namespace {

constexpr DWORD kWinHttpCannotConnect = 12029; // ERROR_WINHTTP_CANNOT_CONNECT
constexpr std::uint64_t kHandleMagic = 0x58574850484E4431ULL;

struct FakeWinHttpHandle {
    std::uint64_t magic = kHandleMagic;
    std::string target;
};

std::mutex g_whp_mutex;
std::unordered_map<void*, FakeWinHttpHandle*> g_whp_handles;

std::string WideToUtf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    return out;
}

void* AllocHandle(const std::string& target) {
    auto* h = new FakeWinHttpHandle();
    h->target = target;
    std::lock_guard<std::mutex> lock(g_whp_mutex);
    g_whp_handles[h] = h;
    return h;
}

std::string DescribeHandle(void* h) {
    std::lock_guard<std::mutex> lock(g_whp_mutex);
    auto it = g_whp_handles.find(h);
    if (it == g_whp_handles.end()) return "<invalid>";
    return it->second->target;
}

} // namespace

extern "C" {

void* WINAPI WinHttpOpen(const wchar_t* agent, DWORD /*access*/, const wchar_t* /*proxy*/, const wchar_t* /*bypass*/, DWORD /*flags*/) {
    return AllocHandle("session:" + WideToUtf8(agent));
}

void* WINAPI WinHttpConnect(void* /*session*/, const wchar_t* server_name, std::uint16_t port, DWORD /*reserved*/) {
    return AllocHandle(WideToUtf8(server_name) + ":" + std::to_string(port));
}

void* WINAPI WinHttpOpenRequest(void* connect,
                                const wchar_t* verb,
                                const wchar_t* object_name,
                                const wchar_t* /*version*/,
                                const wchar_t* /*referrer*/,
                                const wchar_t** /*accept_types*/,
                                DWORD /*flags*/) {
    return AllocHandle(DescribeHandle(connect) + " " + WideToUtf8(verb) + " " + WideToUtf8(object_name));
}

BOOL WINAPI WinHttpCloseHandle(void* handle) {
    FakeWinHttpHandle* ptr = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_whp_mutex);
        auto it = g_whp_handles.find(handle);
        if (it == g_whp_handles.end()) {
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
        ptr = it->second;
        g_whp_handles.erase(it);
    }
    delete ptr;
    return TRUE;
}

BOOL WINAPI WinHttpCrackUrl(const wchar_t* url, DWORD url_len, DWORD flags, void* url_components) {
    using CrackFn = BOOL(WINAPI*)(const wchar_t*, DWORD, DWORD, void*);
    static CrackFn real_crack = []() -> CrackFn {
        HMODULE sys = LoadLibraryExW(L"winhttp.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return sys ? reinterpret_cast<CrackFn>(GetProcAddress(sys, "WinHttpCrackUrl")) : nullptr;
    }();
    if (!real_crack) {
        SetLastError(ERROR_CALL_NOT_IMPLEMENTED);
        return FALSE;
    }
    return real_crack(url, url_len, flags, url_components);
}

BOOL WINAPI WinHttpAddRequestHeaders(void* /*req*/, const wchar_t* /*hdrs*/, DWORD /*len*/, DWORD /*mods*/) { return TRUE; }
BOOL WINAPI WinHttpSetOption(void* /*h*/, DWORD /*opt*/, void* /*buf*/, DWORD /*len*/) { return TRUE; }
BOOL WINAPI WinHttpSetTimeouts(void* /*h*/, int /*res*/, int /*conn*/, int /*send*/, int /*recv*/) { return TRUE; }
void* WINAPI WinHttpSetStatusCallback(void* /*h*/, void* /*cb*/, DWORD /*notif*/, std::uintptr_t /*reserved*/) { return nullptr; }

BOOL WINAPI WinHttpSendRequest(void* req, const wchar_t* /*hdrs*/, DWORD /*hdr_len*/, void* /*opt*/, DWORD /*opt_len*/, DWORD /*total_len*/, std::uintptr_t /*ctx*/) {
    XSX_LOG_INFO("NET_GUARD", "Blocked WinHttpSendRequest -> " + DescribeHandle(req));
    SetLastError(kWinHttpCannotConnect);
    return FALSE;
}

BOOL WINAPI WinHttpReceiveResponse(void* req, void* /*reserved*/) {
    XSX_LOG_INFO("NET_GUARD", "Blocked WinHttpReceiveResponse -> " + DescribeHandle(req));
    SetLastError(kWinHttpCannotConnect);
    return FALSE;
}

BOOL WINAPI WinHttpWriteData(void* /*req*/, const void* /*buf*/, DWORD /*to_write*/, DWORD* written) {
    if (written) *written = 0;
    SetLastError(kWinHttpCannotConnect);
    return FALSE;
}

BOOL WINAPI WinHttpQueryDataAvailable(void* /*req*/, DWORD* avail) {
    if (avail) *avail = 0;
    SetLastError(kWinHttpCannotConnect);
    return FALSE;
}

BOOL WINAPI WinHttpReadData(void* /*req*/, void* /*buf*/, DWORD /*to_read*/, DWORD* read_out) {
    if (read_out) *read_out = 0;
    SetLastError(kWinHttpCannotConnect);
    return FALSE;
}

BOOL WINAPI WinHttpQueryHeaders(void* /*req*/, DWORD /*info_level*/, const wchar_t* /*name*/, void* /*buf*/, DWORD* /*buf_len*/, DWORD* /*index*/) {
    SetLastError(kWinHttpCannotConnect);
    return FALSE;
}

} // extern "C"
