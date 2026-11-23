#include "common/logger.h"

#include <windows.h>

#include <cstdint>
#include <cstring>

extern "C" {

HRESULT WINAPI XGameRuntimeInitialize() {
    XSX_LOG_STUB("xgameruntime.dll", "XGameRuntimeInitialize");
    return S_OK;
}

void WINAPI XGameRuntimeUninitialize() {
    XSX_LOG_STUB("xgameruntime.dll", "XGameRuntimeUninitialize");
}

HRESULT WINAPI XSystemGetConsoleId(std::size_t id_size, char* id_out, std::size_t* used_out) {
    XSX_LOG_STUB("xgameruntime.dll", "XSystemGetConsoleId");
    constexpr const char kFakeConsoleId[] = "00000000.00000000.00000000.00000000";
    constexpr std::size_t kNeeded = sizeof(kFakeConsoleId);
    if (used_out) {
        *used_out = kNeeded;
    }
    if (!id_out || id_size < kNeeded) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::memcpy(id_out, kFakeConsoleId, kNeeded);
    return S_OK;
}

std::uint32_t WINAPI XSystemGetDeviceType() {
    XSX_LOG_STUB("xgameruntime.dll", "XSystemGetDeviceType");
    return 4; // XSystemDeviceType::XboxScarlettAnaconda
}

HRESULT WINAPI XGameUiShowPlayerProfileCardAsync(void* async, void* user, std::uint64_t target_xuid) {
    (void)async; (void)user; (void)target_xuid;
    XSX_LOG_STUB("xgameruntime.dll", "XGameUiShowPlayerProfileCardAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XGameUiShowTextEntryAsync(void* async, const char* title, const char* desc, const char* def_text, std::uint32_t scope, std::uint32_t max_chars) {
    (void)async; (void)title; (void)desc; (void)def_text; (void)scope; (void)max_chars;
    XSX_LOG_STUB("xgameruntime.dll", "XGameUiShowTextEntryAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync(void* async) {
    (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XNetworkingQuerySecurityInformationForUrlAsync(void* async, const char* url) {
    (void)async; (void)url;
    XSX_LOG_STUB("xgameruntime.dll", "XNetworkingQuerySecurityInformationForUrlAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreAcquireLicenseForDurablesAsync(void* ctx, const char* store_id, void* async) {
    (void)ctx; (void)store_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreAcquireLicenseForDurablesAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreAcquireLicenseForPackageAsync(void* ctx, const char* pkg_id, void* async) {
    (void)ctx; (void)pkg_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreAcquireLicenseForPackageAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreGetUserCollectionsIdAsync(void* ctx, const char* service_ticket, const char* publisher_id, void* async) {
    (void)ctx; (void)service_ticket; (void)publisher_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreGetUserCollectionsIdAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreGetUserPurchaseIdAsync(void* ctx, const char* service_ticket, const char* publisher_id, void* async) {
    (void)ctx; (void)service_ticket; (void)publisher_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreGetUserPurchaseIdAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreQueryAssociatedProductsAsync(void* ctx, std::uint32_t kinds, void* async) {
    (void)ctx; (void)kinds; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreQueryAssociatedProductsAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreQueryConsumableBalanceRemainingAsync(void* ctx, const char* store_id, void* async) {
    (void)ctx; (void)store_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreQueryConsumableBalanceRemainingAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreQueryEntitledProductsAsync(void* ctx, std::uint32_t kinds, void* async) {
    (void)ctx; (void)kinds; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreQueryEntitledProductsAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreQueryGameLicenseAsync(void* ctx, void* async) {
    (void)ctx; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreQueryGameLicenseAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreReportConsumableFulfillmentAsync(void* ctx, const char* store_id, std::uint32_t qty, GUID tracking_id, void* async) {
    (void)ctx; (void)store_id; (void)qty; (void)tracking_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreReportConsumableFulfillmentAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreShowProductPageUIAsync(void* ctx, const char* store_id, void* async) {
    (void)ctx; (void)store_id; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreShowProductPageUIAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreShowPurchaseUIAsync(void* ctx, const char* store_id, const char* name, const char* price, void* async) {
    (void)ctx; (void)store_id; (void)name; (void)price; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreShowPurchaseUIAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XStoreShowRedeemTokenUIAsync(void* ctx, const char* token, const char** allowed_ids, std::size_t count, BOOL allow_ui, void* async) {
    (void)ctx; (void)token; (void)allowed_ids; (void)count; (void)allow_ui; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XStoreShowRedeemTokenUIAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XUserGetTokenAndSignatureAsync(void* user, std::uint32_t options, const char* method, const char* url, std::size_t hdr_cnt, const void* hdrs, std::size_t body_sz, const void* body, void* async) {
    (void)user; (void)options; (void)method; (void)url; (void)hdr_cnt; (void)hdrs; (void)body_sz; (void)body; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XUserGetTokenAndSignatureAsync");
    return E_NOTIMPL;
}

HRESULT WINAPI XUserResolvePrivilegeWithUiAsync(void* user, std::uint32_t options, std::uint32_t priv, void* async) {
    (void)user; (void)options; (void)priv; (void)async;
    XSX_LOG_STUB("xgameruntime.dll", "XUserResolvePrivilegeWithUiAsync");
    return E_NOTIMPL;
}

} // extern "C"
