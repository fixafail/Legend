#include "shims/xgameruntime/xgr_types.h"
#include "common/logger.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

using QueryApiImplFn = HRESULT(WINAPI*)(const GUID*, REFIID, void**);

QueryApiImplFn ResolveQueryApiImpl() {
    HMODULE h_xgr = GetModuleHandleW(L"xgameruntime.dll");
    if (!h_xgr) {
        HMODULE h_self = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&ResolveQueryApiImpl), &h_self) &&
            h_self) {
            wchar_t mod_path[MAX_PATH]{};
            const DWORD len = GetModuleFileNameW(h_self, mod_path, MAX_PATH);
            if (len > 0 && len < MAX_PATH) {
                const auto xgr_path =
                    std::filesystem::path(mod_path).parent_path() / L"xgameruntime.dll";
                h_xgr = LoadLibraryExW(xgr_path.c_str(), nullptr,
                                       LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            }
        }
    }
    return h_xgr ? reinterpret_cast<QueryApiImplFn>(GetProcAddress(h_xgr, "QueryApiImpl")) : nullptr;
}

constexpr HRESULT kErrWinHttpNameNotResolved = static_cast<HRESULT>(0x80072EE7u);
constexpr char kOfflineMsg[] = "Blocked by xsx_emulator Offline Network Guard (libHttpClient)";

struct HcHttpCallObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::mutex mutex;
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> req_headers;
    std::vector<std::uint8_t> req_body;
    bool retry_allowed = false;
    std::uint32_t retry_cache_id = 0;
    std::uint32_t retry_delay_sec = 2;
    std::uint32_t timeout_sec = 30;
    std::uint32_t timeout_window_sec = 20;
    bool tracing = false;
    std::uint32_t status_code = 0;
    HRESULT net_error = kErrWinHttpNameNotResolved;
};

using HcCallHandle = HcHttpCallObject*;

std::atomic<bool> g_hc_initialized{false};
std::atomic<std::uint32_t> g_hc_trace_level{0};

constexpr GUID kGuidAsyncTaskQueue = {0x073B7DCB, 0x1FCF, 0x4030, {0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28}};

HRESULT CALLBACK OfflinePerformWork(xsx::xgr::XAsyncBlock* /*async*/) {
    return S_OK;
}

HRESULT ScheduleSimpleAsync(xsx::xgr::XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    void* obj = nullptr;
    auto query_fn = ResolveQueryApiImpl();
    HRESULT hr = query_fn ? query_fn(&kGuidAsyncTaskQueue, kGuidAsyncTaskQueue, &obj) : E_FAIL;
    if (FAILED(hr) || !obj) {
        if (async->callback) async->callback(async);
        return S_OK;
    }
    auto** vtable = *reinterpret_cast<void***>(obj);
    using RunFn = HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, xsx::xgr::XAsyncWork);
    using ReleaseFn = ULONG(WINAPI*)(void*);
    auto pRun = reinterpret_cast<RunFn>(vtable[6]);     // +0x30 = XAsyncRun
    auto pRel = reinterpret_cast<ReleaseFn>(vtable[2]); // +0x10 = Release
    hr = pRun(obj, async, &OfflinePerformWork);
    pRel(obj);
    return hr;
}

} // namespace

extern "C" {

HRESULT __cdecl HCInitialize(void* /*args*/) {
    g_hc_initialized.store(true, std::memory_order_release);
    XSX_LOG_INFO("NET_GUARD", "HCInitialize (offline libHttpClient sandbox active)");
    return S_OK;
}

void __cdecl HCCleanup() {
    g_hc_initialized.store(false, std::memory_order_release);
}

HRESULT __cdecl HCCleanupAsync(xsx::xgr::XAsyncBlock* async) {
    g_hc_initialized.store(false, std::memory_order_release);
    return ScheduleSimpleAsync(async);
}

bool __cdecl HCIsInitialized() {
    return g_hc_initialized.load(std::memory_order_acquire);
}

HRESULT __cdecl HCGetLibVersion(const char** version_out) {
    if (!version_out) return E_INVALIDARG;
    *version_out = "xsx-offline-2610";
    return S_OK;
}

HRESULT __cdecl HCMemSetFunctions(void* /*mem_alloc*/, void* /*mem_free*/) { return S_OK; }
HRESULT __cdecl HCMemGetFunctions(void** /*mem_alloc*/, void** /*mem_free*/) { return S_OK; }

HRESULT __cdecl HCHttpCallCreate(HcCallHandle* call_out) {
    if (!call_out) return E_INVALIDARG;
    *call_out = new HcHttpCallObject();
    return S_OK;
}

HcCallHandle __cdecl HCHttpCallDuplicateHandle(HcCallHandle call) {
    if (call) call->ref_count.fetch_add(1, std::memory_order_relaxed);
    return call;
}

HRESULT __cdecl HCHttpCallCloseHandle(HcCallHandle call) {
    if (call && call->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete call;
    }
    return S_OK;
}

HRESULT __cdecl HCHttpCallSetTracing(HcCallHandle call, bool enabled) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->tracing = enabled;
    return S_OK;
}

HRESULT __cdecl HCHttpCallGetRequestUrl(HcCallHandle call, const char** url_out) {
    if (!call || !url_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *url_out = call->url.c_str();
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestSetUrl(HcCallHandle call, const char* method, const char* url) {
    if (!call || !method || !url) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->method = method;
    call->url = url;
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestGetUrl(HcCallHandle call, const char** method_out, const char** url_out) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    if (method_out) *method_out = call->method.c_str();
    if (url_out) *url_out = call->url.c_str();
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestSetHeader(HcCallHandle call, const char* name, const char* value, bool /*allow_tracing*/) {
    if (!call || !name || !value) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    for (auto& kv : call->req_headers) {
        if (kv.first == name) {
            kv.second = value;
            return S_OK;
        }
    }
    call->req_headers.emplace_back(name, value);
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestGetNumHeaders(HcCallHandle call, std::uint32_t* count_out) {
    if (!call || !count_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *count_out = static_cast<std::uint32_t>(call->req_headers.size());
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestGetHeaderAtIndex(HcCallHandle call, std::uint32_t idx, const char** name_out, const char** val_out) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    if (idx >= call->req_headers.size()) return E_INVALIDARG;
    if (name_out) *name_out = call->req_headers[idx].first.c_str();
    if (val_out) *val_out = call->req_headers[idx].second.c_str();
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestSetRequestBodyBytes(HcCallHandle call, const std::uint8_t* bytes, std::uint32_t size) {
    if (!call || (size > 0 && !bytes)) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    if (size > 0) call->req_body.assign(bytes, bytes + size);
    else call->req_body.clear();
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestSetRequestBodyString(HcCallHandle call, const char* body) {
    if (!call || !body) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    const std::size_t len = std::strlen(body);
    call->req_body.assign(reinterpret_cast<const std::uint8_t*>(body),
                          reinterpret_cast<const std::uint8_t*>(body) + len);
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestGetRequestBodyBytes(HcCallHandle call, const std::uint8_t** bytes_out, std::uint32_t* size_out) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    if (bytes_out) *bytes_out = call->req_body.empty() ? nullptr : call->req_body.data();
    if (size_out) *size_out = static_cast<std::uint32_t>(call->req_body.size());
    return S_OK;
}

HRESULT __cdecl HCHttpCallRequestSetRetryAllowed(HcCallHandle call, bool allowed) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->retry_allowed = allowed;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestGetRetryAllowed(HcCallHandle call, bool* allowed_out) {
    if (!call || !allowed_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *allowed_out = call->retry_allowed;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestSetRetryCacheId(HcCallHandle call, std::uint32_t id) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->retry_cache_id = id;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestGetRetryCacheId(HcCallHandle call, std::uint32_t* id_out) {
    if (!call || !id_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *id_out = call->retry_cache_id;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestSetRetryDelay(HcCallHandle call, std::uint32_t delay_sec) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->retry_delay_sec = delay_sec;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestGetRetryDelay(HcCallHandle call, std::uint32_t* delay_out) {
    if (!call || !delay_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *delay_out = call->retry_delay_sec;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestSetTimeout(HcCallHandle call, std::uint32_t timeout_sec) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->timeout_sec = timeout_sec;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestGetTimeout(HcCallHandle call, std::uint32_t* timeout_out) {
    if (!call || !timeout_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *timeout_out = call->timeout_sec;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestSetTimeoutWindow(HcCallHandle call, std::uint32_t window_sec) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    call->timeout_window_sec = window_sec;
    return S_OK;
}
HRESULT __cdecl HCHttpCallRequestGetTimeoutWindow(HcCallHandle call, std::uint32_t* window_out) {
    if (!call || !window_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *window_out = call->timeout_window_sec;
    return S_OK;
}

HRESULT __cdecl HCHttpCallPerformAsync(HcCallHandle call, xsx::xgr::XAsyncBlock* async) {
    if (!call || !async) return E_INVALIDARG;
    std::string url_copy;
    std::string method_copy;
    {
        std::lock_guard<std::mutex> lock(call->mutex);
        url_copy = call->url;
        method_copy = call->method;
        call->status_code = 0;
        call->net_error = kErrWinHttpNameNotResolved;
    }
    XSX_LOG_INFO("NET_GUARD", "Blocked HCHttpCallPerformAsync: " + method_copy + " " + url_copy);
    return ScheduleSimpleAsync(async);
}

HRESULT __cdecl HCHttpCallResponseGetStatusCode(HcCallHandle call, std::uint32_t* code_out) {
    if (!call || !code_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    *code_out = call->status_code;
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetNetworkErrorCode(HcCallHandle call, HRESULT* err_out, std::uint32_t* platform_err_out) {
    if (!call) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(call->mutex);
    if (err_out) *err_out = call->net_error;
    if (platform_err_out) *platform_err_out = 12007u; // ERROR_INTERNET_NAME_NOT_RESOLVED / ERROR_WINHTTP_NAME_NOT_RESOLVED
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetPlatformNetworkErrorMessage(HcCallHandle call, const char** msg_out) {
    if (!call || !msg_out) return E_INVALIDARG;
    *msg_out = kOfflineMsg;
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetResponseString(HcCallHandle call, const char** str_out) {
    if (!call || !str_out) return E_INVALIDARG;
    *str_out = "";
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetResponseBodyBytesSize(HcCallHandle call, std::size_t* sz_out) {
    if (!call || !sz_out) return E_INVALIDARG;
    *sz_out = 0;
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetResponseBodyBytes(HcCallHandle call, std::size_t /*buf_sz*/, std::uint8_t* /*dst*/, std::size_t* used_out) {
    if (!call) return E_INVALIDARG;
    if (used_out) *used_out = 0;
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetNumHeaders(HcCallHandle call, std::uint32_t* num_out) {
    if (!call || !num_out) return E_INVALIDARG;
    *num_out = 0;
    return S_OK;
}

HRESULT __cdecl HCHttpCallResponseGetHeaderAtIndex(HcCallHandle call, std::uint32_t /*idx*/, const char** name_out, const char** val_out) {
    if (!call) return E_INVALIDARG;
    if (name_out) *name_out = nullptr;
    if (val_out) *val_out = nullptr;
    return E_INVALIDARG;
}

HRESULT __cdecl HCHttpCallResponseGetHeader(HcCallHandle call, const char* /*name*/, const char** val_out) {
    if (!call || !val_out) return E_INVALIDARG;
    *val_out = nullptr;
    return S_OK;
}

HRESULT __cdecl HCSettingsGetTraceLevel(std::uint32_t* level_out) {
    if (!level_out) return E_INVALIDARG;
    *level_out = g_hc_trace_level.load(std::memory_order_acquire);
    return S_OK;
}

void __cdecl HCTraceSetEtwEnabled(bool /*enabled*/) {}

void __cdecl HCTraceImplMessage(const char* /*area*/, std::uint32_t /*level*/, const char* /*format*/, ...) {}

} // extern "C"
