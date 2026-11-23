#include "shims/xgameruntime/providers.h"
#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

// Offizielle dynamische Einstiegspunkte von xgameruntime.dll (durch xgameruntime.lib im Spiel geladen)
HRESULT WINAPI DllCanUnloadNow() {
    return xsx::xgr::IsSandboxRuntimeInitialized() ? S_FALSE : S_OK;
}

HRESULT WINAPI InitializeApiImplEx2(std::uint64_t api_version,
                                    std::uint64_t min_version,
                                    std::uint64_t options,
                                    void* extra) {
    return xsx::xgr::InitializeSandboxRuntime(api_version, min_version, options, extra);
}

HRESULT WINAPI InitializeApiImplEx(std::uint64_t api_version,
                                   std::uint64_t min_version,
                                   std::uint64_t options) {
    return InitializeApiImplEx2(api_version, min_version, options, nullptr);
}

HRESULT WINAPI InitializeApiImpl(std::uint64_t api_version, std::uint64_t min_version) {
    return InitializeApiImplEx2(api_version, min_version, 0, nullptr);
}

HRESULT WINAPI QueryApiImpl(const GUID* provider_guid, REFIID iid, void** api_out) {
    return xsx::xgr::QuerySandboxApiImpl(provider_guid, iid, api_out);
}

void WINAPI UninitializeApiImpl() {
    xsx::xgr::UninitializeSandboxRuntime();
}

bool WINAPI XErrorReport(HRESULT hr, const char* message) {
    XSX_LOG_WARN("XErrorReport", message ? message : "<null>");
    (void)hr;
    return false;
}

// Preload-Anker fuer xmem.dll (DEC-016)
void WINAPI XsxEnsureGameRuntimeLinked() {
    // Bewusst leichtgewichtig: Das Linken gegen dieses Symbol erzwingt das Vorladen
    // dieser xgameruntime.dll in PEB->Ldr vor dem ersten LoadLibraryExW(..., 0x800).
}

// Direkte benannte C-Exporte (abwaertskompatibel zu PKT-01)
HRESULT WINAPI XGameRuntimeInitialize() {
    return InitializeApiImpl(0x633600002712ULL, 0x65F400001EDDULL);
}

void WINAPI XGameRuntimeUninitialize() {
    UninitializeApiImpl();
}

HRESULT WINAPI XSystemGetConsoleId(std::size_t id_size, char* id_out, std::size_t* used_out) {
    return xsx::xgr::SandboxGetConsoleId(id_size, id_out, used_out);
}

std::uint32_t WINAPI XSystemGetDeviceType() {
    return xsx::xgr::SandboxGetDeviceType();
}

HRESULT WINAPI XGameUiShowPlayerProfileCardAsync(void* async, void* /*user*/, std::uint64_t /*target_xuid*/) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XGameUiShowTextEntryAsync(void* async, const char* /*title*/, const char* /*desc*/, const char* /*def_text*/, std::uint32_t /*scope*/, std::uint32_t /*max_chars*/) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync(void* async) {
    return xsx::xgr::SandboxNetworkingQueryLocalUdpPortAsync(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async));
}

HRESULT WINAPI XNetworkingQuerySecurityInformationForUrlAsync(void* async, const char* url) {
    return xsx::xgr::SandboxNetworkingQuerySecurityForUrlAsync(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), url);
}

HRESULT WINAPI XStoreAcquireLicenseForDurablesAsync(void* /*ctx*/, const char* /*store_id*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XStoreAcquireLicenseForPackageAsync(void* /*ctx*/, const char* /*pkg_id*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XStoreGetUserCollectionsIdAsync(void* /*ctx*/, const char* /*service_ticket*/, const char* /*publisher_id*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), E_NOTIMPL);
}

HRESULT WINAPI XStoreGetUserPurchaseIdAsync(void* /*ctx*/, const char* /*service_ticket*/, const char* /*publisher_id*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), E_NOTIMPL);
}

HRESULT WINAPI XStoreQueryAssociatedProductsAsync(void* /*ctx*/, std::uint32_t /*kinds*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XStoreQueryConsumableBalanceRemainingAsync(void* /*ctx*/, const char* /*store_id*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XStoreQueryEntitledProductsAsync(void* /*ctx*/, std::uint32_t /*kinds*/, void* async) {
    return xsx::xgr::SandboxCompleteAsyncSimple(
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async), S_OK);
}

HRESULT WINAPI XStoreQueryGameLicenseAsync(void* ctx, void* async) {
    return xsx::xgr::SandboxStoreQueryGameLicenseAsync(
        reinterpret_cast<xsx::xgr::XStoreContextHandle>(ctx),
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async));
}

HRESULT WINAPI XStoreReportConsumableFulfillmentAsync(void* /*ctx*/, const char* /*store_id*/, std::uint32_t /*qty*/, GUID /*tracking_id*/, void* async) {
    return async ? S_OK : E_INVALIDARG;
}

HRESULT WINAPI XStoreShowProductPageUIAsync(void* /*ctx*/, const char* /*store_id*/, void* async) {
    return async ? E_NOTIMPL : E_INVALIDARG;
}

HRESULT WINAPI XStoreShowPurchaseUIAsync(void* /*ctx*/, const char* /*store_id*/, const char* /*name*/, const char* /*price*/, void* async) {
    return async ? E_NOTIMPL : E_INVALIDARG;
}

HRESULT WINAPI XStoreShowRedeemTokenUIAsync(void* /*ctx*/, const char* /*token*/, const char** /*allowed_ids*/, std::size_t /*count*/, BOOL /*allow_ui*/, void* async) {
    return async ? E_NOTIMPL : E_INVALIDARG;
}

HRESULT WINAPI XUserGetTokenAndSignatureAsync(void* user,
                                             std::uint32_t options,
                                             const char* method,
                                             const char* url,
                                             std::size_t hdr_cnt,
                                             const void* hdrs,
                                             std::size_t body_sz,
                                             const void* body,
                                             void* async) {
    return xsx::xgr::SandboxUserGetTokenAndSignatureAsync(
        reinterpret_cast<xsx::xgr::XUserHandle>(user), options, method, url, hdr_cnt, hdrs, body_sz, body,
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async));
}

HRESULT WINAPI XUserResolvePrivilegeWithUiAsync(void* user, std::uint32_t options, std::uint32_t priv, void* async) {
    return xsx::xgr::SandboxUserResolvePrivilegeWithUiAsync(
        reinterpret_cast<xsx::xgr::XUserHandle>(user), options, priv,
        reinterpret_cast<xsx::xgr::XAsyncBlock*>(async));
}

} // extern "C"
