#include "shims/xgameruntime/providers.h"
#include "shims/xgameruntime/accessibility_provider.h"
#include "shims/xgameruntime/profile_picker.h"
#include "shims/xgameruntime/gamesave_provider.h"
#include "shims/xgameruntime/task_queue.h"
#include "common/logger.h"
#include "common/api_abort.h"
#include "common/vfs_sandbox.h"
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <mutex>
#include <string>
#include <unordered_set>
#include <vector>

namespace xsx::xgr {

namespace {

// ---------------------------------------------------------------------------
// GUID-Helfer & Fallback-COM-Basis
// ---------------------------------------------------------------------------
constexpr GUID MakeGuid(std::uint32_t d1, std::uint16_t d2, std::uint16_t d3,
                        std::uint8_t b0, std::uint8_t b1, std::uint8_t b2, std::uint8_t b3,
                        std::uint8_t b4, std::uint8_t b5, std::uint8_t b6, std::uint8_t b7) {
    return GUID{d1, d2, d3, {b0, b1, b2, b3, b4, b5, b6, b7}};
}

bool GuidEqual(const GUID* a, const GUID& b) {
    if (!a) return false;
    return std::memcmp(a, &b, sizeof(GUID)) == 0;
}

std::string GuidToString(const GUID* g) {
    if (!g) return "<null-guid>";
    char buf[64]{};
    std::snprintf(buf, sizeof(buf),
                  "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                  static_cast<unsigned long>(g->Data1), g->Data2, g->Data3,
                  g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
                  g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
    return buf;
}

// Alle 20 Provider-GUIDs (17 in game_scarlett_master.exe + 3 in XCurl / libHttpClient.GDK)
constexpr GUID kGuidAsyncTaskQueue = MakeGuid(0x073B7DCB, 0x1FCF, 0x4030, 0x94, 0xBE, 0xE3, 0xC9, 0xEB, 0x62, 0x34, 0x28);
constexpr GUID kGuidXUser          = MakeGuid(0x01ACD177, 0x91F9, 0x4763, 0xA3, 0x8E, 0xCC, 0xBB, 0x55, 0xCE, 0x32, 0xE0);
constexpr GUID kIidUserGamertag    = MakeGuid(0xCEF4FAC0, 0x7676, 0x4A94, 0xA1, 0x19, 0x4C, 0x43, 0xF9, 0xEB, 0x5B, 0x74);
constexpr GUID kGuidXStore         = MakeGuid(0x0DD112AC, 0x7C24, 0x448C, 0xB9, 0x2B, 0x39, 0x60, 0xFB, 0x5B, 0xD3, 0x0C);
constexpr GUID kGuidXGameSave      = MakeGuid(0x704C3F58, 0xE629, 0x4CC2, 0xB1, 0x97, 0x30, 0x51, 0x1B, 0x99, 0x6F, 0xE2);
constexpr GUID kGuidXPackage       = MakeGuid(0xAF406016, 0xE850, 0x4AA8, 0xA8, 0x8D, 0x2F, 0x3D, 0xCB, 0x9D, 0xAC, 0x7E);
constexpr GUID kGuidXSystem        = MakeGuid(0xE349BD1A, 0xFC20, 0x4E40, 0xB9, 0x9C, 0x41, 0x78, 0xCC, 0x6B, 0x40, 0x9F);
constexpr GUID kGuidXAnalytics     = MakeGuid(0xB884675D, 0xB738, 0x4A9C, 0x81, 0x5D, 0x9A, 0x9A, 0x1E, 0x0C, 0x6C, 0x9B);
constexpr GUID kGuidXGameTitle     = MakeGuid(0x973A344E, 0x24BF, 0x4D0F, 0x84, 0x57, 0x56, 0xC5, 0x34, 0x89, 0x2B, 0x29);
constexpr GUID kGuidXThread        = MakeGuid(0x8836FE87, 0xEDB9, 0x4FE3, 0x8D, 0xAD, 0x05, 0xF0, 0xD2, 0xCD, 0x5B, 0x40);
constexpr GUID kGuidXError         = MakeGuid(0x8CA467F7, 0x22E8, 0x4096, 0x84, 0x56, 0xBB, 0x8A, 0xA1, 0x3F, 0x79, 0xD8);
constexpr GUID kGuidXNetworking    = MakeGuid(0x37E56907, 0x2F10, 0x41E8, 0xB7, 0x2F, 0x36, 0xED, 0xB1, 0x85, 0x33, 0x1A);
constexpr GUID kGuidXGameUi        = MakeGuid(0xDFCD4649, 0x4FF8, 0x4043, 0xBA, 0x07, 0x35, 0xD6, 0x07, 0xDF, 0x98, 0xB0);
constexpr GUID kGuidXAccessibility = MakeGuid(0x3E241977, 0x6237, 0x41E9, 0x85, 0x59, 0x10, 0x2C, 0x2D, 0x99, 0x83, 0xF1);
constexpr GUID kGuidXGameApp       = MakeGuid(0x1B339674, 0x328D, 0x4283, 0xA2, 0x00, 0x31, 0x71, 0xF1, 0x8D, 0x36, 0x39);
constexpr GUID kGuidXAppCapture1   = MakeGuid(0xA4F1AEE2, 0x4BF1, 0x4485, 0xB0, 0x08, 0xA7, 0xC2, 0x6D, 0x52, 0xAC, 0x27);
constexpr GUID kGuidXAppCapture2   = MakeGuid(0x186D5592, 0xA72D, 0x45FB, 0x95, 0x60, 0x11, 0xAE, 0xD0, 0xE6, 0x64, 0x7A);
constexpr GUID kGuidXDisplay       = MakeGuid(0x03F0FE74, 0xFDD9, 0x4E5C, 0xB6, 0x30, 0xF9, 0x33, 0x9C, 0x47, 0xAC, 0xC5);
constexpr GUID kGuidGameEnv        = MakeGuid(0xF4FAF4D4, 0x2D04, 0x4FCE, 0xB3, 0xE0, 0x47, 0x4A, 0x71, 0x3A, 0x3E, 0x84);
constexpr GUID kGuidXGameEvent     = MakeGuid(0xBBFBDCC7, 0xBFE7, 0x409B, 0xA5, 0xCA, 0xED, 0xF0, 0x54, 0x96, 0x0B, 0x4D);
constexpr GUID kGuidXGameStream    = MakeGuid(0x0A2192AA, 0xB2D5, 0x4D58, 0x83, 0xBE, 0x38, 0x3B, 0x6D, 0x80, 0x79, 0x9E);
constexpr GUID kGuidXGameInvite    = MakeGuid(0x0651AAE2, 0x4012, 0x4077, 0xBF, 0x84, 0x8B, 0x90, 0x97, 0x09, 0x0E, 0x2C);
constexpr GUID kGuidUnknown7D82    = MakeGuid(0x7D824997, 0x10DC, 0x45AB, 0x86, 0xB7, 0x27, 0x37, 0x76, 0x7C, 0x0B, 0xF1);
constexpr GUID kGuidUnknown95FD    = MakeGuid(0x95FD18D2, 0x74DD, 0x4D7C, 0xAA, 0x1B, 0x0B, 0x51, 0x82, 0x76, 0x65, 0xD6);

constexpr GUID kIidXDisplay = MakeGuid(0x35F07670, 0x706E, 0x4BFB, 0x94, 0x76, 0x09, 0x07, 0x98, 0xC5, 0xEB, 0xF3);
constexpr GUID kIidXNetworking = MakeGuid(0xBF2346B2, 0x39AF, 0x4658, 0xB5, 0xEA, 0x44, 0x71, 0x3C, 0x7E, 0x83, 0xB3);
constexpr GUID kIidXPackage = MakeGuid(0x0B9D556E, 0xAB70, 0x43F4, 0xBA, 0xA0, 0x99, 0x99, 0xAC, 0x4C, 0xB0, 0x40);
constexpr GUID kIidGameEnv = MakeGuid(0x41A4E10C, 0x5A7E, 0x41D9, 0x8C, 0x37, 0x37, 0xBD, 0xE6, 0x2A, 0x07, 0xD6);
constexpr GUID kIidXAccessibility = MakeGuid(0xD722B373, 0x8C4D, 0x4692, 0x9E, 0x51, 0xD6, 0xAD, 0x9B, 0x37, 0xAA, 0x7D);
constexpr GUID kIidXGameTitle = MakeGuid(0x2549F142, 0x6419, 0x4A06, 0x97, 0xB5, 0x93, 0x1A, 0xAB, 0x7C, 0x2F, 0x34);
constexpr GUID kIidXSystem = MakeGuid(0x1861CF2E, 0xE18B, 0x4834, 0xA9, 0xF5, 0xB4, 0xA4, 0xE6, 0xEF, 0xB4, 0xCF);
constexpr GUID kIidXGameSave = MakeGuid(0x1BFFF3AF, 0xF14A, 0x40A3, 0x8E, 0x35, 0x9A, 0xDA, 0x90, 0x65, 0x93, 0xF9);
constexpr GUID kIidXGameUi = MakeGuid(0xEAF669DF, 0x5542, 0x4590, 0x99, 0xA3, 0x8D, 0xC0, 0x61, 0xF8, 0x37, 0xCC);
constexpr GUID kIidXStore = MakeGuid(0xB09D803C, 0x2414, 0x4A05, 0x82, 0xC6, 0x66, 0xDF, 0xDC, 0x9E, 0x9A, 0x44);
constexpr GUID kIidXStoreEx = MakeGuid(0x2D42FEA5, 0xE71D, 0x4B76, 0x97, 0xCD, 0xC5, 0x0A, 0xFB, 0xB3, 0xAE, 0x5D);
constexpr GUID kIidXAppCapture = MakeGuid(0x22E672D7, 0xB4E3, 0x406C, 0xBD, 0x50, 0x8F, 0x0D, 0x25, 0x23, 0x6F, 0x9E);

using Vtable = const void* const*;
struct Provider;
struct InterfaceView {
    Vtable vtable;
    Provider* owner;
};
struct InterfaceSpec {
    GUID iid;
    Vtable vtable = nullptr;
};
struct Provider {
    struct Entry { GUID iid; InterfaceView view; };
    GUID id;
    const char* name;
    InterfaceView base;
    std::vector<Entry> extensions;
    std::atomic<ULONG> references{0};

    // GDK services are stateless module-lifetime objects. Requests for a view
    // take an external reference without allocating or rebuilding method tables.
    Provider(GUID provider_id, const char* label, Vtable table,
             std::initializer_list<InterfaceSpec> supported = {})
        : id(provider_id), name(label), base{table, this} {
        extensions.reserve(supported.size());
        for (const auto& ext : supported) {
            extensions.push_back({ext.iid, {ext.vtable ? ext.vtable : table, this}});
        }
    }

    HRESULT Query(REFIID iid, void** out) {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (IsEqualGUID(iid, id) || IsEqualGUID(iid, __uuidof(IUnknown))) {
            *out = &base;
        } else {
            for (auto& entry : extensions) {
                if (IsEqualGUID(iid, entry.iid)) { *out = &entry.view; break; }
            }
        }
        if (!*out) return E_NOINTERFACE;
        references.fetch_add(1, std::memory_order_relaxed);
        return S_OK;
    }
};

HRESULT WINAPI BaseQi(InterfaceView* self, REFIID iid, void** out) {
    return self->owner->Query(iid, out);
}
ULONG WINAPI BaseAddRef(InterfaceView* self) {
    return self->owner->references.fetch_add(1, std::memory_order_relaxed) + 1;
}
ULONG WINAPI BaseRelease(InterfaceView* self) {
    return self->owner->references.fetch_sub(1, std::memory_order_relaxed) - 1;
}

// AUD-30 (A30-01): GDK APIs whose result is not an HRESULT, by provider (GUID Data1) and slot, from the GDKX thunk
// library (whose slots the title's own thunks call, verified against game_scarlett_master.exe) and its headers. The
// thunks of a bool API keep only AL: E_NOTIMPL (0x80004001) there read as true, and a value API got 0x80004001. A
// listed bool or value slot that reaches the fallback therefore stops the title with a report; a void one is logged.
// Every listed slot the title or its libraries call has an implementation (AUD-F2), so the stop is a guard.
struct TypedSlot {
    std::uint32_t provider;
    std::uint16_t offset;
    char kind; // 'b' bool or value, 'v' void
    const char* api;
};
constexpr TypedSlot kTypedSlots[] = {
    {0x073B7DCBu, 0x80, 'b', "XTaskQueueDispatch"}, {0x073B7DCBu, 0x88, 'v', "XTaskQueueCloseHandle"},
    {0x073B7DCBu, 0xA8, 'v', "XTaskQueueUnregisterWaiter"}, {0x073B7DCBu, 0xC0, 'v', "XTaskQueueUnregisterMonitor"},
    {0x073B7DCBu, 0xC8, 'b', "XTaskQueueGetCurrentProcessTaskQueue"},
    {0x073B7DCBu, 0xD0, 'v', "XTaskQueueSetCurrentProcessTaskQueue"}, {0x073B7DCBu, 0x28, 'v', "XAsyncCancel"},
    {0x073B7DCBu, 0x50, 'v', "XAsyncComplete"}, {0x073B7DCBu, 0xE8, 'v', "XThreadAssertNotTimeSensitive"},
    {0x073B7DCBu, 0xF0, 'b', "XThreadIsTimeSensitive"},
    {0x186D5592u, 0x18, 'b', "XAppBroadcastIsAppBroadcasting"},
    {0x186D5592u, 0x38, 'b', "XAppBroadcastUnregisterIsAppBroadcastingChanged"},
    {0x186D5592u, 0x90, 'b', "XAppCaptureUnRegisterMetadataPurged"},
    {0x1B339674u, 0x28, 'v', "XDisplayCloseTimeoutDeferralHandle"},
    {0x0651AAE2u, 0x20, 'b', "XGameInviteUnregisterForEvent"},
    {0x704C3F58u, 0x30, 'v', "XGameSaveCloseProvider"}, {0x704C3F58u, 0x88, 'v', "XGameSaveCloseContainer"},
    {0x704C3F58u, 0xC0, 'v', "XGameSaveCloseUpdate"},
    {0xDFCD4649u, 0x118, 'v', "XGameUiTextEntryClose"},
    {0x973A344Eu, 0x20, 'v', "XLaunchNewGame"},
    {0x37E56907u, 0x38, 'b', "XNetworkingUnregisterPreferredLocalUdpMultiplayerPortChanged"},
    {0x37E56907u, 0x88, 'b', "XNetworkingUnregisterConnectivityHintChanged"},
    {0xAF406016u, 0x20, 'b', "XPackageIsPackagedProcess"}, {0xAF406016u, 0x30, 'v', "XPackageCloseInstallationMonitorHandle"},
    {0xAF406016u, 0x38, 'v', "XPackageGetInstallationProgress"}, {0xAF406016u, 0x40, 'b', "XPackageUpdateInstallationMonitor"},
    {0xAF406016u, 0x50, 'b', "XPackageUnregisterInstallationProgressChanged"},
    {0xAF406016u, 0xB0, 'b', "XPackageUnregisterPackageInstalled"}, {0xAF406016u, 0x110, 'b', "XPackageUninstallPackage"},
    {0x0DD112ACu, 0x80, 'b', "XStoreProductsQueryHasMorePages"}, {0x0DD112ACu, 0x98, 'v', "XStoreCloseProductsQueryHandle"},
    {0x0DD112ACu, 0xB0, 'b', "XStoreIsLicenseValid"}, {0x0DD112ACu, 0xB8, 'v', "XStoreCloseLicenseHandle"},
    {0x0DD112ACu, 0x218, 'b', "XStoreUnregisterGameLicenseChanged"},
    {0x0DD112ACu, 0x228, 'b', "XStoreUnregisterPackageLicenseLost"},
    {0xE349BD1Au, 0x38, 'b', "XSystemIsHandleValid"}, {0xE349BD1Au, 0x40, 'v', "XSystemAllowFullDownloadBandwidth"},
    {0x01ACD177u, 0x120, 'v', "XUserCloseSignOutDeferralHandle"},
    {0x8836FE87u, 0x18, 'b', "XGameRuntimeIsFeatureAvailable"},
};

template <std::size_t SlotOffset>
HRESULT WINAPI FallbackStub(InterfaceView* self) {
    for (const auto& typed : kTypedSlots) {
        if (typed.provider != self->owner->id.Data1 || typed.offset != SlotOffset) continue;
        if (typed.kind == 'b') {
            char method[160]{};
            std::snprintf(method, sizeof(method), "%s (+0x%zX) has no implementation and no HRESULT to report it", typed.api,
                          SlotOffset);
            xsx::AbortUnimplementedApi(self->owner->name, static_cast<unsigned>(SlotOffset / 8u), method, _ReturnAddress());
        }
        static std::atomic<std::uint32_t> void_logs{0};
        if (void_logs.fetch_add(1u, std::memory_order_relaxed) < 64u)
            XSX_LOG_WARN("QueryApiImpl", std::string(typed.api) + " (void) has no implementation; the call does nothing");
        return S_OK; // a void API: the thunk ignores the value
    }
    static std::mutex log_m;
    static std::unordered_set<std::string> logged;
    const std::string key = std::string(self->owner->name) +
                            "+0x" + ([&] {
                                char b[16]{};
                                std::snprintf(b, sizeof(b), "%zX", SlotOffset);
                                return std::string(b);
                            })();
    std::lock_guard<std::mutex> lock(log_m);
    if (logged.insert(key).second) {
        XSX_LOG_STUB("QueryApiImpl", key);
    }
    // PKT-30 (RA C-06): a slot without an implementation reports that, instead of S_OK with its outputs unwritten.
    // Every slot the title was seen to call is implemented (XAccessibility, XThread assert, XStore, XPackage, XDisplay).
    return E_NOTIMPL;
}

template <std::size_t... Is>
const void* const* BuildFallbackVtableImpl(std::index_sequence<Is...>) {
    static const void* table[96] = {
        reinterpret_cast<const void*>(&BaseQi),
        reinterpret_cast<const void*>(&BaseAddRef),
        reinterpret_cast<const void*>(&BaseRelease),
        reinterpret_cast<const void*>(&FallbackStub<(Is + 3) * 8>)...
    };
    return table;
}

const void* const* GetFallbackVtable() {
    static const void* const* tbl = BuildFallbackVtableImpl(std::make_index_sequence<93>{});
    return tbl;
}

// AUD-30: registrations for state that never changes in this runtime (licenses, connectivity, broadcasting, invites,
// package installs). Register hands out a token and keeps it, the callback never runs; Unregister reports whether
// the token was registered, as the GDK's registration tables do.
std::mutex g_no_event_mutex;
std::unordered_set<std::uint64_t> g_no_event_tokens;
std::uint64_t g_no_event_next = 0x4E4F45560000ull;

HRESULT RegisterNoEventToken(XTaskQueueRegistrationToken* token) {
    if (!token) return E_POINTER;
    std::lock_guard<std::mutex> lock(g_no_event_mutex);
    token->token = ++g_no_event_next;
    g_no_event_tokens.insert(token->token);
    return S_OK;
}
bool UnregisterNoEventToken(std::uint64_t token) {
    std::lock_guard<std::mutex> lock(g_no_event_mutex);
    return g_no_event_tokens.erase(token) != 0;
}
// (queue, context, callback, token)
HRESULT WINAPI VtRegisterNoEvent(void* /*self*/, void* /*queue*/, void* /*context*/, void* callback,
                                 XTaskQueueRegistrationToken* token) {
    if (!callback) return E_INVALIDARG;
    return RegisterNoEventToken(token);
}
// (token, wait)
bool WINAPI VtUnregisterNoEvent(void* /*self*/, XTaskQueueRegistrationToken token, bool /*wait*/) {
    return UnregisterNoEventToken(token.token);
}
// XStore: (storeContext or license, queue, context, callback, token) and (storeContext or license, token, wait)
HRESULT WINAPI VtRegisterNoEventWithOwner(void* /*self*/, void* owner, void* /*queue*/, void* /*context*/, void* callback,
                                          XTaskQueueRegistrationToken* token) {
    if (!owner || !callback) return E_INVALIDARG;
    return RegisterNoEventToken(token);
}
bool WINAPI VtUnregisterNoEventWithOwner(void* /*self*/, void* /*owner*/, XTaskQueueRegistrationToken token, bool /*wait*/) {
    return UnregisterNoEventToken(token.token);
}

// AUD-30: XAppBroadcast (186D5592): nothing broadcasts this title. XGameInvite (0651AAE2): no invites arrive.
bool WINAPI VtAppBroadcastIsAppBroadcasting(void* /*self*/) {
    return false;
}
const void* const* GetXAppBroadcastVtable() {
    static const void* vt[96]{};
    static std::once_flag once;
    std::call_once(once, [] {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3]  = reinterpret_cast<const void*>(&VtAppBroadcastIsAppBroadcasting); // +0x18
        vt[6]  = reinterpret_cast<const void*>(&VtRegisterNoEvent);               // +0x30 RegisterIsAppBroadcastingChanged
        vt[7]  = reinterpret_cast<const void*>(&VtUnregisterNoEvent);             // +0x38
        vt[17] = reinterpret_cast<const void*>(&VtRegisterNoEvent);               // +0x88 XAppCaptureRegisterMetadataPurged
        vt[18] = reinterpret_cast<const void*>(&VtUnregisterNoEvent);             // +0x90 XAppCaptureUnRegisterMetadataPurged
    });
    return vt;
}
const void* const* GetXGameInviteVtable() {
    static const void* vt[96]{};
    static std::once_flag once;
    std::call_once(once, [] {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtRegisterNoEvent);   // +0x18 XGameInviteRegisterForEvent
        vt[4] = reinterpret_cast<const void*>(&VtUnregisterNoEvent); // +0x20 XGameInviteUnregisterForEvent
    });
    return vt;
}

// AUD-30: provider 1B339674: XLaunchUri (+0x18), XDisplayAcquireTimeoutDeferral (+0x20) and its close (+0x28), all
// called by the title. A deferral keeps the display on, as a Windows display-required power request does.
struct DisplayDeferral {
    std::uint64_t magic = 0x444953504445464Cull;
    HANDLE request = nullptr;
};
HRESULT WINAPI VtDisplayAcquireTimeoutDeferral(void* /*self*/, void** handle) {
    if (!handle) return E_POINTER;
    *handle = nullptr;
    REASON_CONTEXT reason{};
    reason.Version = POWER_REQUEST_CONTEXT_VERSION;
    reason.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    reason.Reason.SimpleReasonString = const_cast<wchar_t*>(L"XDisplayAcquireTimeoutDeferral");
    auto* deferral = new DisplayDeferral();
    deferral->request = PowerCreateRequest(&reason);
    if (deferral->request == INVALID_HANDLE_VALUE || !PowerSetRequest(deferral->request, PowerRequestDisplayRequired)) {
        const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
        if (deferral->request != INVALID_HANDLE_VALUE) CloseHandle(deferral->request);
        delete deferral;
        return FAILED(hr) ? hr : E_FAIL;
    }
    *handle = deferral;
    return S_OK;
}
void WINAPI VtDisplayCloseTimeoutDeferralHandle(void* /*self*/, void* handle) {
    auto* deferral = static_cast<DisplayDeferral*>(handle);
    if (!deferral || deferral->magic != DisplayDeferral{}.magic) {
        if (handle) XSX_LOG_WARN("XDisplay", "XDisplayCloseTimeoutDeferralHandle with a handle that is no deferral");
        return;
    }
    PowerClearRequest(deferral->request, PowerRequestDisplayRequired);
    CloseHandle(deferral->request);
    deferral->magic = 0;
    delete deferral;
}
const void* const* GetXGameAppVtable() {
    static const void* vt[96]{};
    static std::once_flag once;
    std::call_once(once, [] {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[4] = reinterpret_cast<const void*>(&VtDisplayAcquireTimeoutDeferral);     // +0x20
        vt[5] = reinterpret_cast<const void*>(&VtDisplayCloseTimeoutDeferralHandle); // +0x28
    });
    return vt;
}

// ---------------------------------------------------------------------------
// Globaler Offline-Zustand
// ---------------------------------------------------------------------------
std::mutex g_rt_mutex;
bool g_rt_initialized = false;
std::uint32_t g_rt_init_refs = 0;

} // namespace

struct XUserObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::uint64_t xuid = 0x000901F9F8A7B6C5ULL;
    XUserLocalId local_id{1};
    std::string gamertag = "PlayerOne";
};

struct XStoreContextObject {
    std::atomic<std::uint32_t> ref_count{1};
    XUserHandle user = nullptr;
};

struct XStoreLicenseObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::string id;
    bool valid = true;
};

struct XPackageMountObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::filesystem::path mount_path;
};

namespace {

// ---------------------------------------------------------------------------
// 1. Async / TaskQueue (073B7DCB-1FCF-4030-94BE-E3C9EB623428)
// ---------------------------------------------------------------------------
HRESULT WINAPI VtAsyncGetStatus(void* /*self*/, XAsyncBlock* async, bool wait) {
    return TaskQueueEngine::Instance().AsyncGetStatus(async, wait);
}
HRESULT WINAPI VtAsyncGetResultSize(void* /*self*/, XAsyncBlock* async, std::size_t* sz) {
    return TaskQueueEngine::Instance().AsyncGetResultSize(async, sz);
}
void WINAPI VtAsyncCancel(void* /*self*/, XAsyncBlock* async) {
    TaskQueueEngine::Instance().AsyncCancel(async);
}
HRESULT WINAPI VtAsyncRun(void* /*self*/, XAsyncBlock* async, XAsyncWork work) {
    return TaskQueueEngine::Instance().AsyncRun(async, work);
}
HRESULT WINAPI VtAsyncGetResult(void* /*self*/, XAsyncBlock* async, const void* id, std::size_t sz, void* buf, std::size_t* used) {
    return TaskQueueEngine::Instance().AsyncGetResult(async, id, sz, buf, used);
}
HRESULT WINAPI VtAsyncBeginAlloc(void* /*self*/, XAsyncBlock* async, void* ctx, const void* id, const char* idn, XAsyncProvider prov, std::size_t ctx_sz) {
    return TaskQueueEngine::Instance().AsyncBeginAlloc(async, ctx, id, idn, prov, ctx_sz);
}
HRESULT WINAPI VtAsyncSchedule(void* /*self*/, XAsyncBlock* async, std::uint32_t delay_ms) {
    return TaskQueueEngine::Instance().AsyncSchedule(async, delay_ms);
}
void WINAPI VtAsyncComplete(void* /*self*/, XAsyncBlock* async, HRESULT hr, std::size_t req_sz) {
    TaskQueueEngine::Instance().AsyncComplete(async, hr, req_sz);
}
HRESULT WINAPI VtAsyncBegin(void* /*self*/, XAsyncBlock* async, void* ctx, const void* id, const char* idn, XAsyncProvider prov) {
    return TaskQueueEngine::Instance().AsyncBegin(async, ctx, id, idn, prov);
}
HRESULT WINAPI VtTqCreate(void* /*self*/, XTaskQueueDispatchMode wm, XTaskQueueDispatchMode cm, XTaskQueueHandle* q) {
    return TaskQueueEngine::Instance().CreateTaskQueue(wm, cm, q);
}
HRESULT WINAPI VtTqGetPort(void* /*self*/, XTaskQueueHandle q, XTaskQueuePort port, XTaskQueuePortHandle* pout) {
    return TaskQueueEngine::Instance().GetPort(q, port, pout);
}
HRESULT WINAPI VtTqCreateComposite(void* /*self*/, XTaskQueuePortHandle wp, XTaskQueuePortHandle cp, XTaskQueueHandle* q) {
    return TaskQueueEngine::Instance().CreateCompositeTaskQueue(wp, cp, q);
}
HRESULT WINAPI VtTqDupHandle(void* /*self*/, XTaskQueueHandle q, XTaskQueueHandle* dout) {
    return TaskQueueEngine::Instance().DuplicateHandle(q, dout);
}
bool WINAPI VtTqDispatch(void* /*self*/, XTaskQueueHandle q, XTaskQueuePort port, std::uint32_t timeout_ms) {
    return TaskQueueEngine::Instance().Dispatch(q, port, timeout_ms);
}
void WINAPI VtTqClose(void* /*self*/, XTaskQueueHandle q) {
    TaskQueueEngine::Instance().CloseTaskQueue(q);
}
HRESULT WINAPI VtTqTerm(void* /*self*/, XTaskQueueHandle q, bool wait, void* ctx, XTaskQueueTerminatedCallback cb) {
    return TaskQueueEngine::Instance().Terminate(q, wait, ctx, cb);
}
HRESULT WINAPI VtTqSubmitDelayed(void* /*self*/, XTaskQueueHandle q, XTaskQueuePort port, std::uint32_t delay_ms, void* ctx, XTaskQueueCallback cb) {
    return TaskQueueEngine::Instance().SubmitDelayedCallback(q, port, delay_ms, ctx, cb);
}
void WINAPI VtTqUnregWaiter(void* /*self*/, XTaskQueueHandle q, XTaskQueueRegistrationToken tok) {
    TaskQueueEngine::Instance().UnregisterWaiter(q, tok);
}
HRESULT WINAPI VtTqSubmitCallback(void* /*self*/, XTaskQueueHandle q, XTaskQueuePort port, void* ctx, XTaskQueueCallback cb) {
    return TaskQueueEngine::Instance().SubmitCallback(q, port, ctx, cb);
}
HRESULT WINAPI VtTqRegisterWaiter(void* /*self*/, XTaskQueueHandle q, XTaskQueuePort port, HANDLE h, void* ctx, XTaskQueueCallback cb, XTaskQueueRegistrationToken* tok) {
    return TaskQueueEngine::Instance().RegisterWaiter(q, port, h, ctx, cb, tok);
}
HRESULT WINAPI VtTqRegisterMonitor(void* /*self*/, XTaskQueueHandle q, void* ctx, XTaskQueueMonitorCallback cb,
                                   XTaskQueueRegistrationToken* tok) {
    return TaskQueueEngine::Instance().RegisterMonitor(q, ctx, cb, tok);
}
void WINAPI VtTqUnregMonitor(void* /*self*/, XTaskQueueHandle q, XTaskQueueRegistrationToken tok) {
    TaskQueueEngine::Instance().UnregisterMonitor(q, tok);
}
bool WINAPI VtTqGetProcessQueue(void* /*self*/, XTaskQueueHandle* qout) {
    return TaskQueueEngine::Instance().GetCurrentProcessTaskQueue(qout);
}
void WINAPI VtTqSetProcessQueue(void* /*self*/, XTaskQueueHandle q) {
    TaskQueueEngine::Instance().SetCurrentProcessTaskQueue(q);
}

// XThread time-sensitivity is per thread (XThreadSetTimeSensitive / XThreadIsTimeSensitive).
thread_local bool t_time_sensitive = false;

// +0xE8 is XThreadAssertNotTimeSensitive (GDKX xgameruntime.lib: QueryApiImpl 073B7DCB-..., [rax+0E8h]), called at the
// start of every GDK API thunk. The console asserts in debug builds; here a time-sensitive caller is logged once per
// thread.
void WINAPI VtThreadAssertNotTimeSensitive(void* /*self*/) {
    thread_local bool reported = false;
    if (t_time_sensitive && !reported) {
        reported = true;
        XSX_LOG_WARN("XThread", "A GDK API that may block was called on a thread marked time sensitive");
    }
}
// XThreadSetTimeSensitive (+0xD8), XThreadIsTimeSensitive (+0xF0) and the GDK-internal XThreadVerifyNotTimeSensitive
// (+0xE0, an HRESULT without arguments, used by the GDK's own blocking APIs) on the XAsync/XTaskQueue provider.
HRESULT WINAPI VtThreadSetTimeSensitive(void* /*self*/, bool ts) {
    t_time_sensitive = ts;
    return S_OK;
}
bool WINAPI VtThreadIsTimeSensitive(void* /*self*/) {
    return t_time_sensitive;
}
HRESULT WINAPI VtThreadVerifyNotTimeSensitive(void* self) {
    // The console's release runtime reports a time-sensitive caller in its debug output only; the call succeeds.
    VtThreadAssertNotTimeSensitive(self);
    return S_OK;
}

const void* const* GetAsyncTaskQueueVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        const auto* fb = GetFallbackVtable();
        std::memcpy(vt, fb, sizeof(vt));
        vt[3]  = reinterpret_cast<const void*>(&VtAsyncGetStatus);      // +0x18
        vt[4]  = reinterpret_cast<const void*>(&VtAsyncGetResultSize);  // +0x20
        vt[5]  = reinterpret_cast<const void*>(&VtAsyncCancel);         // +0x28
        vt[6]  = reinterpret_cast<const void*>(&VtAsyncRun);            // +0x30
        // AUD-30 (A30-02/03): slots as the GDKX thunks call them; the title's thunks are the same code (XTaskQueue-
        // Terminate +0xB0 at RVA 0x55DDA98, SubmitDelayedCallback +0x98 at 0x55DDB3C, XAsyncBegin +0x38 at 0x55DDDA8,
        // GetPort +0x70 at 0x55DD8B0). Before, +0x38/+0x58 and +0x68/+0x70 were swapped and +0x90..+0xB8 shifted:
        // a title Terminate ran its callback as a submitted callback, a SubmitDelayedCallback terminated the queue.
        vt[7]  = reinterpret_cast<const void*>(&VtAsyncBegin);          // +0x38 XAsyncBegin
        vt[8]  = reinterpret_cast<const void*>(&VtAsyncBeginAlloc);     // +0x40 (no GDKX thunk; kept for the shim's own callers)
        vt[9]  = reinterpret_cast<const void*>(&VtAsyncSchedule);       // +0x48
        vt[10] = reinterpret_cast<const void*>(&VtAsyncComplete);       // +0x50
        vt[11] = reinterpret_cast<const void*>(&VtAsyncGetResult);      // +0x58 XAsyncGetResult
        vt[12] = reinterpret_cast<const void*>(&VtTqCreate);            // +0x60
        vt[13] = reinterpret_cast<const void*>(&VtTqCreateComposite);   // +0x68
        vt[14] = reinterpret_cast<const void*>(&VtTqGetPort);           // +0x70
        vt[15] = reinterpret_cast<const void*>(&VtTqDupHandle);         // +0x78
        vt[16] = reinterpret_cast<const void*>(&VtTqDispatch);          // +0x80
        vt[17] = reinterpret_cast<const void*>(&VtTqClose);             // +0x88
        vt[18] = reinterpret_cast<const void*>(&VtTqSubmitCallback);    // +0x90
        vt[19] = reinterpret_cast<const void*>(&VtTqSubmitDelayed);     // +0x98
        vt[20] = reinterpret_cast<const void*>(&VtTqRegisterWaiter);    // +0xA0
        vt[21] = reinterpret_cast<const void*>(&VtTqUnregWaiter);       // +0xA8
        vt[22] = reinterpret_cast<const void*>(&VtTqTerm);              // +0xB0
        vt[23] = reinterpret_cast<const void*>(&VtTqRegisterMonitor);   // +0xB8
        vt[24] = reinterpret_cast<const void*>(&VtTqUnregMonitor);      // +0xC0
        vt[25] = reinterpret_cast<const void*>(&VtTqGetProcessQueue);   // +0xC8
        vt[26] = reinterpret_cast<const void*>(&VtTqSetProcessQueue);   // +0xD0
        vt[27] = reinterpret_cast<const void*>(&VtThreadSetTimeSensitive);       // +0xD8
        vt[28] = reinterpret_cast<const void*>(&VtThreadVerifyNotTimeSensitive); // +0xE0
        vt[29] = reinterpret_cast<const void*>(&VtThreadAssertNotTimeSensitive); // +0xE8 (0x1455DE023)
        vt[30] = reinterpret_cast<const void*>(&VtThreadIsTimeSensitive);        // +0xF0
        built = true;
    }
    return vt;
}

// ---------------------------------------------------------------------------
// 2. XUser Provider (01ACD177-91F9-4763-A38E-CCBB55CE32E0)
// ---------------------------------------------------------------------------
XUserObject* MakeDefaultUser() {
    return new XUserObject();
}

HRESULT WINAPI VtUserDuplicate(void* /*self*/, XUserHandle user, XUserHandle* dup) {
    if (!user || !dup) return E_INVALIDARG;
    user->ref_count.fetch_add(1, std::memory_order_relaxed);
    *dup = user;
    return S_OK;
}
void WINAPI VtUserClose(void* /*self*/, XUserHandle user) {
    if (user && user->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete user;
    }
}
std::int32_t WINAPI VtUserCompare(void* /*self*/, XUserHandle u1, XUserHandle u2) {
    if (u1 == u2) return 0;
    if (!u1) return -1;
    if (!u2) return 1;
    return (u1->local_id.value == u2->local_id.value) ? 0 : (u1->local_id.value < u2->local_id.value ? -1 : 1);
}
HRESULT WINAPI VtUserGetMaxUsers(void* /*self*/, std::uint32_t* max_users) {
    if (!max_users) return E_POINTER;
    *max_users = 4;
    return S_OK;
}
HRESULT WINAPI VtUserAddAsync(void* /*self*/, std::uint32_t options, XAsyncBlock* async) {
    if (GetEnvironmentVariableW(L"XSX_TRACE_INPUT", nullptr, 0))
        XSX_LOG_INFO("XUser", "XUserAddAsync options=" + std::to_string(options));
    if (!async) return E_INVALIDARG;
    constexpr std::uint32_t silent = 1, allow_guests = 2, default_user_with_ui = 4;
    if ((options & ~(silent | allow_guests | default_user_with_ui)) ||
        ((options & silent) && (options & allow_guests))) return E_INVALIDARG;
    // PKT-39: XSX_SKIP_ACCOUNT_PICKER=1 answers the picker as if the local profile was chosen, for
    // unattended runs; unset or anything else shows the dialog as before (default).
    static const bool skip_picker = [] {
        wchar_t v[4]{};
        return GetEnvironmentVariableW(L"XSX_SKIP_ACCOUNT_PICKER", v, 4) == 1 && v[0] == L'1';
    }();
    if (!(options & (silent | default_user_with_ui)) && !skip_picker)
        return TaskQueueEngine::Instance().RunDialog(async, &VtUserAddAsync, "XUserAddAsync", PickLocalProfile);
    if (!(options & (silent | default_user_with_ui)))
        XSX_LOG_INFO("XUser", "XUserAddAsync: account picker skipped (XSX_SKIP_ACCOUNT_PICKER=1), local profile chosen");
    return TaskQueueEngine::Instance().CompleteWithPayload(async, &VtUserAddAsync, "XUserAddAsync", S_OK, nullptr, 0);
}
HRESULT WINAPI VtUserAddResult(void* /*self*/, XAsyncBlock* async, XUserHandle* new_user) {
    if (!new_user) return E_POINTER;
    *new_user = nullptr;
    const HRESULT hr = TaskQueueEngine::Instance().AsyncGetResult(async, &VtUserAddAsync, 0, nullptr, nullptr);
    if (SUCCEEDED(hr)) *new_user = MakeDefaultUser();
    if (GetEnvironmentVariableW(L"XSX_TRACE_INPUT", nullptr, 0))
        XSX_LOG_INFO("XUser", "XUserAddResult hr=" + std::to_string(hr));
    return hr;
}
HRESULT WINAPI VtUserGetId(void* /*self*/, XUserHandle user, std::uint64_t* xuid_out) {
    if (!user || !xuid_out) return E_INVALIDARG;
    *xuid_out = user->xuid;
    return S_OK;
}
HRESULT WINAPI VtUserFindById(void* /*self*/, std::uint64_t xuid, XUserHandle* user_out) {
    if (!user_out) return E_POINTER;
    auto* u = MakeDefaultUser();
    u->xuid = xuid ? xuid : u->xuid;
    *user_out = u;
    return S_OK;
}
HRESULT WINAPI VtUserGetLocalId(void* /*self*/, XUserHandle user, XUserLocalId* local_id_out) {
    if (!user || !local_id_out) return E_INVALIDARG;
    *local_id_out = user->local_id;
    return S_OK;
}
HRESULT WINAPI VtUserFindByLocalId(void* /*self*/, XUserLocalId id, XUserHandle* user_out) {
    if (!user_out) return E_POINTER;
    auto* u = MakeDefaultUser();
    u->local_id = id;
    *user_out = u;
    return S_OK;
}
HRESULT WINAPI VtUserGetIsGuest(void* /*self*/, XUserHandle user, bool* is_guest) {
    if (!user || !is_guest) return E_INVALIDARG;
    *is_guest = false;
    return S_OK;
}
HRESULT WINAPI VtUserGetState(void* /*self*/, XUserHandle user, std::uint32_t* state_out) {
    if (!user || !state_out) return E_INVALIDARG;
    *state_out = 0; // XUserState::SignedIn
    return S_OK;
}
HRESULT WINAPI VtUserGetGamertag(void* /*self*/,
                                 XUserHandle user,
                                 std::uint32_t component,
                                 std::size_t gamertag_size,
                                 char* gamertag,
                                 std::size_t* used_out) {
    if (!user || component > 3) return E_INVALIDARG;
    // A classic local profile has no modern suffix.
    const char* value = component == 2 ? "" : user->gamertag.c_str();
    const std::size_t needed = component == 2 ? 1 : user->gamertag.size() + 1;
    if (used_out) *used_out = needed;
    if (!gamertag || gamertag_size < needed) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }
    std::memcpy(gamertag, value, needed);
    return S_OK;
}
HRESULT WINAPI VtUserGetGamerPictureAsync(void* /*self*/, XUserHandle /*user*/, std::uint32_t /*size*/, XAsyncBlock* async) {
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtUserGetGamerPictureAsync, "XUserGetGamerPictureAsync", HRESULT_FROM_WIN32(ERROR_NOT_FOUND), nullptr, 0);
}
HRESULT WINAPI VtUserGetGamerPictureResultSize(void* /*self*/, XAsyncBlock* async, std::size_t* sz) {
    return TaskQueueEngine::Instance().AsyncGetResultSize(async, sz);
}
HRESULT WINAPI VtUserGetGamerPictureResult(void* /*self*/, XAsyncBlock* async, std::size_t /*sz*/, void* /*buf*/, std::size_t* /*used*/) {
    return TaskQueueEngine::Instance().AsyncGetResult(async, &VtUserGetGamerPictureAsync, 0, nullptr, nullptr);
}
HRESULT WINAPI VtUserGetAgeGroup(void* /*self*/, XUserHandle user, std::uint32_t* age_group) {
    if (!user || !age_group) return E_INVALIDARG;
    *age_group = 3; // XUserAgeGroup::Adult
    return S_OK;
}
HRESULT WINAPI VtUserCheckPrivilege(void* /*self*/,
                                    XUserHandle user,
                                    std::uint32_t /*options*/,
                                    std::uint32_t /*privilege*/,
                                    bool* has_priv,
                                    std::uint32_t* reason) {
    if (!user || !has_priv) return E_INVALIDARG;
    *has_priv = true;
    if (reason) *reason = 0;
    return S_OK;
}
HRESULT WINAPI VtUserResolvePrivAsync(void* /*self*/,
                                      XUserHandle /*user*/,
                                      std::uint32_t /*options*/,
                                      std::uint32_t /*priv*/,
                                      XAsyncBlock* async) {
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtUserResolvePrivAsync, "XUserResolvePrivilegeWithUiAsync", S_OK, nullptr, 0);
}
HRESULT WINAPI VtUserResolvePrivResult(void* /*self*/, XAsyncBlock* async) {
    return TaskQueueEngine::Instance().AsyncGetResult(async, &VtUserResolvePrivAsync, 0, nullptr, nullptr);
}

constexpr char kOfflineTokenStr[] = "XBL3.0 x=649390992820020901;OfflineSandboxToken";

HRESULT WINAPI VtUserGetTokenAndSigAsync(void* /*self*/,
                                         XUserHandle /*user*/,
                                         std::uint32_t /*options*/,
                                         const char* /*method*/,
                                         const char* url,
                                         std::size_t /*hdr_cnt*/,
                                         const void* /*hdrs*/,
                                         std::size_t /*body_sz*/,
                                         const void* /*body*/,
                                         XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    XSX_LOG_INFO("XUser", std::string("Synthesizing offline token for URL ") + (url ? url : "<none>"));
    const std::size_t token_sz = sizeof(kOfflineTokenStr);
    const std::size_t sig_sz = 1;
    std::vector<std::uint8_t> payload(sizeof(XUserGetTokenAndSignatureData) + token_sz + sig_sz);
    std::memcpy(payload.data() + sizeof(XUserGetTokenAndSignatureData), kOfflineTokenStr, token_sz);
    payload[sizeof(XUserGetTokenAndSignatureData) + token_sz] = 0;
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtUserGetTokenAndSigAsync, "XUserGetTokenAndSignatureAsync", S_OK, payload.data(), payload.size());
}
HRESULT WINAPI VtUserGetTokenAndSigSize(void* /*self*/, XAsyncBlock* async, std::size_t* sz) {
    return TaskQueueEngine::Instance().AsyncGetResultSize(async, sz);
}
HRESULT WINAPI VtUserGetTokenAndSigResult(void* /*self*/,
                                          XAsyncBlock* async,
                                          std::size_t buf_sz,
                                          void* buf,
                                          XUserGetTokenAndSignatureData** data_out,
                                          std::size_t* used_out) {
    std::size_t used = 0;
    const HRESULT hr = TaskQueueEngine::Instance().AsyncGetResult(
        async, &VtUserGetTokenAndSigAsync, buf_sz, buf, &used);
    if (SUCCEEDED(hr) && buf) {
        auto* hdr = reinterpret_cast<XUserGetTokenAndSignatureData*>(buf);
        const char* tok = reinterpret_cast<const char*>(hdr + 1);
        const char* sig = tok + sizeof(kOfflineTokenStr);
        hdr->tokenSize = sizeof(kOfflineTokenStr);
        hdr->signatureSize = 1;
        hdr->token = tok;
        hdr->signature = sig;
        if (data_out) *data_out = hdr;
        if (used_out) *used_out = used;
    }
    return hr;
}
HRESULT WINAPI VtUserGetTokenAndSigUtf16Async(void* /*self*/,
                                              XUserHandle /*user*/,
                                              std::uint32_t /*options*/,
                                              const wchar_t* /*method*/,
                                              const wchar_t* /*url*/,
                                              std::size_t /*hdr_cnt*/,
                                              const void* /*hdrs*/,
                                              std::size_t /*body_sz*/,
                                              const void* /*body*/,
                                              XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    constexpr wchar_t kWToken[] = L"XBL3.0 x=649390992820020901;OfflineSandboxToken";
    const std::size_t total = sizeof(XUserGetTokenAndSignatureUtf16Data) + sizeof(kWToken) + sizeof(wchar_t);
    std::vector<std::uint8_t> payload(total, 0);
    std::memcpy(payload.data() + sizeof(XUserGetTokenAndSignatureUtf16Data), kWToken, sizeof(kWToken));
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtUserGetTokenAndSigUtf16Async, "XUserGetTokenAndSignatureUtf16Async", S_OK, payload.data(), payload.size());
}
HRESULT WINAPI VtUserGetTokenAndSigUtf16Size(void* /*self*/, XAsyncBlock* async, std::size_t* sz) {
    return TaskQueueEngine::Instance().AsyncGetResultSize(async, sz);
}
HRESULT WINAPI VtUserGetTokenAndSigUtf16Result(void* /*self*/,
                                               XAsyncBlock* async,
                                               std::size_t buf_sz,
                                               void* buf,
                                               XUserGetTokenAndSignatureUtf16Data** data_out,
                                               std::size_t* used_out) {
    std::size_t used = 0;
    const HRESULT hr = TaskQueueEngine::Instance().AsyncGetResult(
        async, &VtUserGetTokenAndSigUtf16Async, buf_sz, buf, &used);
    if (SUCCEEDED(hr) && buf) {
        constexpr std::size_t kTokenCount = sizeof("XBL3.0 x=649390992820020901;OfflineSandboxToken");
        auto* hdr = reinterpret_cast<XUserGetTokenAndSignatureUtf16Data*>(buf);
        const auto* tok = reinterpret_cast<const wchar_t*>(hdr + 1);
        const auto* sig = tok + kTokenCount;
        hdr->tokenCount = kTokenCount;
        hdr->signatureCount = 1;
        hdr->token = tok;
        hdr->signature = sig;
        if (data_out) *data_out = hdr;
        if (used_out) *used_out = used;
    }
    return hr;
}
HRESULT WINAPI VtUserRegisterChangeEvent(void* /*self*/,
                                         XTaskQueueHandle /*q*/,
                                         void* /*ctx*/,
                                         void* /*cb*/,
                                         XTaskQueueRegistrationToken* tok) {
    static std::atomic<std::uint64_t> next_tok{100};
    if (!tok) return E_POINTER;
    tok->token = next_tok.fetch_add(1, std::memory_order_relaxed);
    return S_OK;
}
void WINAPI VtUserUnregisterChangeEvent(void* /*self*/, XTaskQueueRegistrationToken /*tok*/, bool /*wait*/) {}

const void* const* GetXUserVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3]  = reinterpret_cast<const void*>(&VtUserDuplicate);                // +0x18
        vt[4]  = reinterpret_cast<const void*>(&VtUserClose);                    // +0x20
        vt[5]  = reinterpret_cast<const void*>(&VtUserCompare);                  // +0x28
        vt[6]  = reinterpret_cast<const void*>(&VtUserGetMaxUsers);              // +0x30
        vt[7]  = reinterpret_cast<const void*>(&VtUserAddAsync);                 // +0x38
        vt[8]  = reinterpret_cast<const void*>(&VtUserAddResult);                // +0x40
        vt[9]  = reinterpret_cast<const void*>(&VtUserGetLocalId);                    // +0x48
        vt[10] = reinterpret_cast<const void*>(&VtUserFindByLocalId);                 // +0x50
        vt[11] = reinterpret_cast<const void*>(&VtUserGetId);               // +0x58
        vt[12] = reinterpret_cast<const void*>(&VtUserFindById);            // +0x60
        vt[13] = reinterpret_cast<const void*>(&VtUserGetIsGuest);               // +0x68
        vt[14] = reinterpret_cast<const void*>(&VtUserGetState);                 // +0x70
        vt[15] = reinterpret_cast<const void*>(&VtUserGetGamertag);              // +0x78
        vt[16] = reinterpret_cast<const void*>(&VtUserGetGamerPictureAsync);     // +0x80
        vt[17] = reinterpret_cast<const void*>(&VtUserGetGamerPictureResultSize);// +0x88
        vt[18] = reinterpret_cast<const void*>(&VtUserGetGamerPictureResult);    // +0x90
        vt[19] = reinterpret_cast<const void*>(&VtUserGetAgeGroup);              // +0x98
        vt[20] = reinterpret_cast<const void*>(&VtUserCheckPrivilege);           // +0xA0
        vt[21] = reinterpret_cast<const void*>(&VtUserResolvePrivAsync);         // +0xA8
        vt[22] = reinterpret_cast<const void*>(&VtUserResolvePrivResult);        // +0xB0
        vt[23] = reinterpret_cast<const void*>(&VtUserGetTokenAndSigAsync);      // +0xB8
        vt[24] = reinterpret_cast<const void*>(&VtUserGetTokenAndSigSize);       // +0xC0
        vt[25] = reinterpret_cast<const void*>(&VtUserGetTokenAndSigResult);     // +0xC8
        vt[26] = reinterpret_cast<const void*>(&VtUserGetTokenAndSigUtf16Async); // +0xD0
        vt[27] = reinterpret_cast<const void*>(&VtUserGetTokenAndSigUtf16Size);  // +0xD8
        vt[28] = reinterpret_cast<const void*>(&VtUserGetTokenAndSigUtf16Result);// +0xE0
        vt[33] = reinterpret_cast<const void*>(&VtUserRegisterChangeEvent);      // +0x108
        vt[34] = reinterpret_cast<const void*>(&VtUserUnregisterChangeEvent);    // +0x110
        built = true;
    }
    return vt;
}

// ---------------------------------------------------------------------------
// 3. XStore Provider (0DD112AC-7C24-448C-B92B-3960FB5BD30C)
// ---------------------------------------------------------------------------
HRESULT WINAPI VtStoreCreateContext(void* /*self*/, XUserHandle user, XStoreContextHandle* ctx_out) {
    if (!ctx_out) return E_POINTER;
    auto* c = new XStoreContextObject();
    c->user = user;
    *ctx_out = c;
    return S_OK;
}
void WINAPI VtStoreCloseContext(void* /*self*/, XStoreContextHandle ctx) {
    if (ctx && ctx->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete ctx;
    }
}
// AUD-30 (A30-03): +0x28 is XStoreQueryAssociatedProductsAsync(context, productKinds, maxItems, async) in the GDKX
// thunks; this duplicate wrote a handle into productKinds. It has no slot any more.
[[maybe_unused]] HRESULT WINAPI VtStoreDupContext(void* /*self*/, XStoreContextHandle ctx, XStoreContextHandle* dup_out) {
    if (!ctx || !dup_out) return E_INVALIDARG;
    ctx->ref_count.fetch_add(1, std::memory_order_relaxed);
    *dup_out = ctx;
    return S_OK;
}
// No call creates a products query (the query APIs report E_NOTIMPL), so no handle exists to page or close; a call
// with one is logged.
bool WINAPI VtStoreProductsQueryHasMorePages(void* /*self*/, void* query) {
    XSX_LOG_WARN("XStore", "XStoreProductsQueryHasMorePages with a handle no query created: no pages");
    (void)query;
    return false;
}
void WINAPI VtStoreCloseProductsQueryHandle(void* /*self*/, void* query) {
    if (query) XSX_LOG_WARN("XStore", "XStoreCloseProductsQueryHandle with a handle no query created");
}
void WINAPI VtStoreCloseLicenseHandle(void* /*self*/, XStoreLicenseHandle lic) {
    if (lic && lic->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete lic;
    }
}
HRESULT WINAPI VtStoreAcquireLicForPkgAsync(void* /*self*/, XStoreContextHandle /*ctx*/, const char* pkg_id, XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    auto* lic = new XStoreLicenseObject();
    lic->id = pkg_id ? pkg_id : kPackageFullId;
    lic->valid = true;
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtStoreAcquireLicForPkgAsync, "XStoreAcquireLicenseForPackageAsync", S_OK, &lic, sizeof(lic));
}
HRESULT WINAPI VtStoreAcquireLicForPkgResult(void* /*self*/, XAsyncBlock* async, XStoreLicenseHandle* lic_out) {
    if (!lic_out) return E_POINTER;
    std::size_t used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &VtStoreAcquireLicForPkgAsync, sizeof(*lic_out), lic_out, &used);
}
bool WINAPI VtStoreIsLicenseValid(void* /*self*/, XStoreLicenseHandle lic) {
    return lic ? lic->valid : false;
}
HRESULT WINAPI VtStoreQueryGameLicenseAsync(void* /*self*/, XStoreContextHandle /*ctx*/, XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    XStoreGameLicense lic{};
    std::snprintf(lic.skuStoreId, sizeof(lic.skuStoreId), "%s", kGameStoreId);
    lic.isActive = true;
    lic.isTrial = false;
    lic.isTrialOwnedByThisUser = false;
    lic.isDiscLicense = false;
    lic.expirationDate = 0x7FFFFFFFLL;
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtStoreQueryGameLicenseAsync, "XStoreQueryGameLicenseAsync", S_OK, &lic, sizeof(lic));
}
HRESULT WINAPI VtStoreQueryGameLicenseResult(void* /*self*/, XAsyncBlock* async, XStoreGameLicense* lic_out) {
    if (!lic_out) return E_POINTER;
    std::size_t used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &VtStoreQueryGameLicenseAsync, sizeof(*lic_out), lic_out, &used);
}
HRESULT WINAPI VtStoreQueryAddOnLicensesAsync(void* /*self*/, XStoreContextHandle /*ctx*/, XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtStoreQueryAddOnLicensesAsync, "XStoreQueryAddOnLicensesAsync", S_OK, nullptr, 0);
}
HRESULT WINAPI VtStoreQueryAddOnLicensesCount(void* /*self*/, XAsyncBlock* async, std::uint32_t* count_out) {
    const HRESULT hr = TaskQueueEngine::Instance().AsyncGetResult(
        async, &VtStoreQueryAddOnLicensesAsync, 0, nullptr, nullptr);
    if (count_out) *count_out = 0;
    return hr;
}
HRESULT WINAPI VtStoreQueryAddOnLicensesResult(void* /*self*/, XAsyncBlock* /*async*/, std::uint32_t /*count*/, void* /*arr*/) {
    return S_OK;
}
HRESULT WINAPI VtStoreGenericSimpleAsync(void* /*self*/, XStoreContextHandle /*ctx*/, void* /*a1*/, XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    return TaskQueueEngine::Instance().CompleteWithPayload(async, &VtStoreGenericSimpleAsync, "XStoreSimpleAsync", S_OK, nullptr, 0);
}
HRESULT WINAPI VtStoreGenericAsync2(void* /*self*/, XStoreContextHandle /*ctx*/, void* /*a1*/, void* /*a2*/, XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    return TaskQueueEngine::Instance().CompleteWithPayload(async, &VtStoreGenericAsync2, "XStoreSimpleAsync2", S_OK, nullptr, 0);
}
HRESULT WINAPI VtStoreGenericAsyncResult(void* /*self*/, XAsyncBlock* async) {
    return TaskQueueEngine::Instance().AsyncGetResult(async, nullptr, 0, nullptr, nullptr);
}

// The local runtime has no Microsoft Store service for acquiring durable add-ons.
// An accepted XAsyncBlock must still reach its completion port with that failure.
HRESULT WINAPI VtStoreAcquireDurableAsync(void*, XStoreContextHandle store, const char* product, XAsyncBlock* async) {
    if (!store || !product || !*product || !async) return E_INVALIDARG;
    return TaskQueueEngine::Instance().CompleteWithPayload(async, &VtStoreAcquireDurableAsync,
        "XStoreAcquireLicenseForDurablesAsync", E_NOTIMPL, nullptr, 0);
}

HRESULT WINAPI VtStoreAcquireDurableResult(void*, XAsyncBlock* async, XStoreLicenseHandle* license) {
    if (!license) return E_INVALIDARG;
    *license = nullptr;
    return TaskQueueEngine::Instance().AsyncGetResult(async, &VtStoreAcquireDurableAsync, 0, nullptr, nullptr);
}

const void* const* GetXStoreVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3]  = reinterpret_cast<const void*>(&VtStoreCreateContext);           // +0x18
        vt[4]  = reinterpret_cast<const void*>(&VtStoreCloseContext);            // +0x20
        vt[16] = reinterpret_cast<const void*>(&VtStoreProductsQueryHasMorePages); // +0x80
        vt[19] = reinterpret_cast<const void*>(&VtStoreCloseProductsQueryHandle);  // +0x98
        vt[20] = reinterpret_cast<const void*>(&VtStoreAcquireLicForPkgAsync);   // +0xA0
        vt[21] = reinterpret_cast<const void*>(&VtStoreAcquireLicForPkgResult);  // +0xA8
        vt[22] = reinterpret_cast<const void*>(&VtStoreIsLicenseValid);          // +0xB0
        vt[23] = reinterpret_cast<const void*>(&VtStoreCloseLicenseHandle);      // +0xB8 (AUD-30: was at +0x98)
        vt[28] = reinterpret_cast<const void*>(&VtStoreQueryGameLicenseAsync);   // +0xE0
        vt[29] = reinterpret_cast<const void*>(&VtStoreQueryGameLicenseResult);  // +0xE8
        vt[30] = reinterpret_cast<const void*>(&VtStoreQueryAddOnLicensesAsync); // +0xF0
        vt[31] = reinterpret_cast<const void*>(&VtStoreQueryAddOnLicensesCount); // +0xF8
        vt[32] = reinterpret_cast<const void*>(&VtStoreQueryAddOnLicensesResult);// +0x100
        vt[49] = reinterpret_cast<const void*>(&VtStoreGenericSimpleAsync);      // +0x188
        vt[50] = reinterpret_cast<const void*>(&VtStoreGenericAsyncResult);      // +0x190
        vt[51] = reinterpret_cast<const void*>(&VtStoreGenericAsync2);           // +0x198
        vt[52] = reinterpret_cast<const void*>(&VtStoreGenericAsyncResult);      // +0x1A0
        vt[66] = reinterpret_cast<const void*>(&VtRegisterNoEventWithOwner);     // +0x210 RegisterGameLicenseChanged
        vt[67] = reinterpret_cast<const void*>(&VtUnregisterNoEventWithOwner);   // +0x218
        vt[68] = reinterpret_cast<const void*>(&VtRegisterNoEventWithOwner);     // +0x220 RegisterPackageLicenseLost
        vt[69] = reinterpret_cast<const void*>(&VtUnregisterNoEventWithOwner);   // +0x228
        vt[71] = reinterpret_cast<const void*>(&VtStoreAcquireDurableAsync);     // +0x238
        vt[72] = reinterpret_cast<const void*>(&VtStoreAcquireDurableResult);    // +0x240
        built = true;
    }
    return vt;
}

// ---------------------------------------------------------------------------
// 4. XPackage Provider (AF406016-E850-4AA8-A88D-2F3DCB9DAC7E)
// ---------------------------------------------------------------------------
HRESULT WINAPI VtPkgGetCurrentId(void* /*self*/, std::size_t buf_sz, char* buf) {
    constexpr std::size_t needed = sizeof(kPackageFullId);
    if (!buf || buf_sz < needed) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(buf, kPackageFullId, needed);
    return S_OK;
}
bool WINAPI VtPkgIsPackagedProcess(void* /*self*/) {
    return true;
}
HRESULT WINAPI VtPkgFindChunkAvail(void* /*self*/,
                                   const char* /*pkg_id*/,
                                   std::uint32_t /*sel_count*/,
                                   const XPackageChunkSelector* /*sels*/,
                                   std::uint32_t* avail_out) {
    if (!avail_out) return E_POINTER;
    *avail_out = 0; // XPackageChunkAvailability::Ready (Installed)
    return S_OK;
}
HRESULT WINAPI VtPkgEnumerate(void* /*self*/,
                              std::uint32_t /*kind*/,
                              std::uint32_t /*scope*/,
                              void* context,
                              bool(CALLBACK* cb)(void*, const XPackageDetails*)) {
    if (!cb) return S_OK;
    XPackageDetails det{};
    det.packageIdentifier = kPackageFullId;
    det.version = XVersion{{1, 0, 2, 1}};
    det.kind = 0;
    det.displayName = "Americas (Offline Sandbox)";
    det.description = "Xbox Series X Title Package";
    det.publisher = "Rockstar Games";
    det.storeId = kGameStoreId;
    det.installing = false;
    det.index = 0;
    det.count = 1;
    det.ageLimit = 18;
    cb(context, &det);
    return S_OK;
}
HRESULT WINAPI VtPkgMountWithUiAsync(void* /*self*/, const char* pkg_id, XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    auto* m = new XPackageMountObject();
    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    auto base_dir = std::filesystem::path(exe_buf).parent_path();
    if (pkg_id && std::strstr(pkg_id, "story000") != nullptr) {
        m->mount_path = base_dir / L"pack" / L"story000";
    } else {
        m->mount_path = base_dir;
    }
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &VtPkgMountWithUiAsync, "XPackageMountWithUiAsync", S_OK, &m, sizeof(m));
}
HRESULT WINAPI VtPkgMountWithUiResult(void* /*self*/, XAsyncBlock* async, XPackageMountHandle* out) {
    if (!out) return E_POINTER;
    std::size_t used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(async, &VtPkgMountWithUiAsync, sizeof(*out), out, &used);
}
HRESULT WINAPI VtPkgGetMountPathSize(void* /*self*/, XPackageMountHandle m, std::size_t* sz_out) {
    if (!m || !sz_out) return E_INVALIDARG;
    *sz_out = m->mount_path.string().size() + 1;
    return S_OK;
}
HRESULT WINAPI VtPkgGetMountPath(void* /*self*/, XPackageMountHandle m, std::size_t sz, char* buf) {
    if (!m || !buf) return E_INVALIDARG;
    const std::string s = m->mount_path.string();
    if (sz < s.size() + 1) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(buf, s.c_str(), s.size() + 1);
    return S_OK;
}
void WINAPI VtPkgCloseMountHandle(void* /*self*/, XPackageMountHandle m) {
    if (m && m->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete m;
    }
}

// AUD-30 (A30-03): installation monitors (+0x28..+0x50; the title creates, polls and closes them). The package is
// installed completely, so a monitor reports all bytes installed, launchable and completed, and never changes.
// Before, +0x48 RegisterInstallationProgressChanged was the package enumeration, which called the token as a callback.
struct XPackageMonitor {
    std::uint64_t magic = 0x584D4F4E49544F52ull;
};
struct XPackageProgress {
    std::uint64_t totalBytes, installedBytes, launchBytes;
    bool launchable, completed;
};
std::uint64_t InstalledPackageBytes() {
    static const std::uint64_t bytes = [] {
        std::uint64_t total = 0;
        std::error_code ec;
        // Only the game directory the VFS maps G:\ to; without a mapping (no title sandbox) there is nothing to count.
        const std::wstring mapped = xsx::vfs::ResolveVfsPath(L"G:\\", false);
        if (mapped == L"G:\\") return total;
        const std::filesystem::path root = mapped;
        for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end && !ec; it.increment(ec))
            if (it->is_regular_file(ec)) total += it->file_size(ec);
        return total;
    }();
    return bytes;
}
bool IsPackageMonitor(const void* handle) {
    return handle && static_cast<const XPackageMonitor*>(handle)->magic == XPackageMonitor{}.magic;
}
HRESULT WINAPI VtPkgCreateInstallationMonitor(void* /*self*/, const char* id, std::uint32_t /*selector_count*/,
                                              const void* /*selectors*/, std::uint32_t /*interval_ms*/, void* /*queue*/,
                                              void** monitor) {
    if (!monitor) return E_POINTER;
    *monitor = nullptr;
    if (!id) return E_INVALIDARG;
    *monitor = new XPackageMonitor();
    return S_OK;
}
void WINAPI VtPkgCloseInstallationMonitor(void* /*self*/, void* monitor) {
    if (IsPackageMonitor(monitor)) {
        static_cast<XPackageMonitor*>(monitor)->magic = 0;
        delete static_cast<XPackageMonitor*>(monitor);
    } else if (monitor) {
        XSX_LOG_WARN("XPackage", "XPackageCloseInstallationMonitorHandle with a handle that is no monitor");
    }
}
void WINAPI VtPkgGetInstallationProgress(void* /*self*/, void* monitor, XPackageProgress* progress) {
    if (!progress) return;
    if (!IsPackageMonitor(monitor)) {
        char method[128]{};
        std::snprintf(method, sizeof(method), "XPackageGetInstallationProgress(%p) with a handle that is no monitor", monitor);
        xsx::AbortUnimplementedApi("XPackage", 7u, method, _ReturnAddress());
    }
    const std::uint64_t bytes = InstalledPackageBytes();
    *progress = {bytes, bytes, bytes, true, true};
}
bool WINAPI VtPkgUpdateInstallationMonitor(void* /*self*/, void* monitor) {
    (void)monitor;
    return false; // the progress never changes
}
HRESULT WINAPI VtPkgRegisterInstallationProgressChanged(void* /*self*/, void* monitor, void* /*context*/, void* callback,
                                                        XTaskQueueRegistrationToken* token) {
    if (!IsPackageMonitor(monitor) || !callback) return E_INVALIDARG;
    return RegisterNoEventToken(token);
}
bool WINAPI VtPkgUnregisterInstallationProgressChanged(void* /*self*/, void* /*monitor*/, XTaskQueueRegistrationToken token,
                                                       bool /*wait*/) {
    return UnregisterNoEventToken(token.token);
}
bool WINAPI VtPkgUninstallPackage(void* /*self*/, const char* id) {
    XSX_LOG_WARN("XPackage", std::string("XPackageUninstallPackage refused: ") + (id ? id : "<null>"));
    return false;
}

const void* const* GetXPackageVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3]  = reinterpret_cast<const void*>(&VtPkgGetCurrentId);       // +0x18
        vt[4]  = reinterpret_cast<const void*>(&VtPkgIsPackagedProcess);  // +0x20
        vt[5]  = reinterpret_cast<const void*>(&VtPkgCreateInstallationMonitor);              // +0x28
        vt[6]  = reinterpret_cast<const void*>(&VtPkgCloseInstallationMonitor);               // +0x30
        vt[7]  = reinterpret_cast<const void*>(&VtPkgGetInstallationProgress);                // +0x38
        vt[8]  = reinterpret_cast<const void*>(&VtPkgUpdateInstallationMonitor);              // +0x40
        vt[9]  = reinterpret_cast<const void*>(&VtPkgRegisterInstallationProgressChanged);    // +0x48
        vt[10] = reinterpret_cast<const void*>(&VtPkgUnregisterInstallationProgressChanged);  // +0x50
        vt[22] = reinterpret_cast<const void*>(&VtUnregisterNoEvent);                         // +0xB0 UnregisterPackageInstalled
        vt[34] = reinterpret_cast<const void*>(&VtPkgUninstallPackage);                       // +0x110
        vt[12] = reinterpret_cast<const void*>(&VtPkgFindChunkAvail);     // +0x60
        vt[24] = reinterpret_cast<const void*>(&VtPkgGetMountPathSize);   // +0xC0
        vt[25] = reinterpret_cast<const void*>(&VtPkgGetMountPath);       // +0xC8
        vt[26] = reinterpret_cast<const void*>(&VtPkgCloseMountHandle);   // +0xD0
        vt[37] = reinterpret_cast<const void*>(&VtPkgMountWithUiAsync);   // +0x128
        vt[38] = reinterpret_cast<const void*>(&VtPkgMountWithUiResult);  // +0x130
        vt[39] = reinterpret_cast<const void*>(&VtPkgEnumerate);          // +0x138 (0x1455E06EE)
        vt[40] = reinterpret_cast<const void*>(&VtRegisterNoEvent);       // +0x140 RegisterPackageInstalled
        built = true;
    }
    return vt;
}

// ---------------------------------------------------------------------------
// 5. XSystem (E349BD1A) / XAnalytics (B884675D) / XGameTitle (973A344E)
// ---------------------------------------------------------------------------
// XSystemGetXboxLiveSandboxId: the buffer must hold XSystemXboxLiveSandboxIdMaxBytes.
HRESULT WINAPI VtSysGetSandboxId(void* /*self*/, std::size_t sz, char* out, std::size_t* used) {
    if (used) *used = sizeof(kSandboxIdStr);
    if (sz < kXboxLiveSandboxIdMaxBytes || !out) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(out, kSandboxIdStr, sizeof(kSandboxIdStr));
    return S_OK;
}
// XSystemGetAppSpecificDeviceId: the buffer must hold XSystemAppSpecificDeviceIdBytes.
HRESULT WINAPI VtSysGetAppSpecificDeviceId(void* /*self*/, std::size_t sz, char* out, std::size_t* used) {
    if (used) *used = sizeof(kAppSpecificDeviceIdStr);
    if (sz < kAppSpecificDeviceIdBytes || !out) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(out, kAppSpecificDeviceIdStr, sizeof(kAppSpecificDeviceIdStr));
    return S_OK;
}
HRESULT WINAPI VtSysGetConsoleId(void* /*self*/, std::size_t sz, char* out, std::size_t* used) {
    return SandboxGetConsoleId(sz, out, used);
}

const void* const* GetXSystemVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        // Slot order follows the title's wrappers (buffer sizes 0x27, 0x10/0x20, 0x2d; the +0x20
        // result is compared with "RETAIL" at 0x143dda560).
        vt[3] = reinterpret_cast<const void*>(&VtSysGetConsoleId);           // +0x18
        vt[4] = reinterpret_cast<const void*>(&VtSysGetSandboxId);           // +0x20
        vt[5] = reinterpret_cast<const void*>(&VtSysGetAppSpecificDeviceId); // +0x28
        built = true;
    }
    return vt;
}

XSystemAnalyticsInfo* WINAPI VtAnalyticsGetInfo(void* /*self*/, XSystemAnalyticsInfo* out) {
    if (out) {
        std::memset(out, 0, sizeof(*out));
        out->osVersion = XVersion{{10, 0, 26100, 9662}};
        out->hostingOsVersion = XVersion{{10, 0, 26100, 9662}};
        std::snprintf(out->family, sizeof(out->family), "Xbox.Scarlett");
        std::snprintf(out->form, sizeof(out->form), "Xbox Series X");
    }
    return out;
}

const void* const* GetXAnalyticsVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtAnalyticsGetInfo); // +0x18
        built = true;
    }
    return vt;
}

HRESULT WINAPI VtGameGetXboxTitleId(void* /*self*/, std::uint32_t* title_id_out) {
    if (!title_id_out) return E_POINTER;
    *title_id_out = kGameTitleId;
    return S_OK;
}

// AUD-30: XLaunchNewGame (+0x20, called by the title) replaces this title with another program on the console. This
// runtime runs one title; the call stops it with a report instead of returning as if the other game started.
void WINAPI VtLaunchNewGame(void* /*self*/, const char* exe, const char* args, void* /*user*/) {
    char method[200]{};
    std::snprintf(method, sizeof(method), "XLaunchNewGame(\"%s\", \"%s\")", exe ? exe : "", args ? args : "");
    xsx::AbortUnimplementedApi("XGameTitle", 4u, method, _ReturnAddress());
}

const void* const* GetXGameTitleVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtGameGetXboxTitleId); // +0x18
        vt[4] = reinterpret_cast<const void*>(&VtLaunchNewGame);      // +0x20 XLaunchNewGame
        built = true;
    }
    return vt;
}

// ---------------------------------------------------------------------------
// 6. XThread / XError / XNetworking / XDisplay / GameEnvironment
// ---------------------------------------------------------------------------
// AUD-30 (A30-02): provider 8836FE87 holds XGameRuntimeIsFeatureAvailable at +0x18 (GDKX thunk; called by the title),
// not the XThread time-sensitivity calls. Before, it answered with the thread's time-sensitive flag: every feature
// unavailable. A feature is available when this runtime provides its API set; the providers that only report
// E_NOTIMPL (app capture, invites, game UI, launcher, game events, streaming) are not.
bool WINAPI VtGameRuntimeIsFeatureAvailable(void* /*self*/, std::uint32_t feature) {
    switch (feature) {
    case 0:  // XAccessibility
    case 2:  // XAsync
    case 3:  // XAsyncProvider
    case 4:  // XDisplay
    case 5:  // XGame
    case 7:  // XGameSave
    case 10: // XNetworking
    case 11: // XPackage
    case 12: // XPersistentLocalStorage
    case 13: // XSpeechSynthesizer
    case 14: // XStore
    case 15: // XSystem
    case 16: // XTaskQueue
    case 17: // XThread
    case 18: // XUser
    case 19: // XError
        return true;
    default:
        return false;
    }
}
const void* const* GetXThreadVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtGameRuntimeIsFeatureAvailable); // +0x18
        built = true;
    }
    return vt;
}

bool WINAPI VtErrorReport(void* /*self*/, HRESULT hr, const char* msg) {
    char buf[256]{};
    std::snprintf(buf, sizeof(buf), "XErrorReport hr=0x%08lX msg=%s",
                  static_cast<unsigned long>(hr), msg ? msg : "<null>");
    XSX_LOG_WARN("XERROR", buf);
    return false;
}
void WINAPI VtErrorSetCallback(void* /*self*/, void* /*cb*/, void* /*ctx*/) {}
void WINAPI VtErrorSetOptions(void* /*self*/, std::uint32_t /*opt1*/, std::uint32_t /*opt2*/) {}
const void* const* GetXErrorVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtErrorReport);      // +0x18
        vt[4] = reinterpret_cast<const void*>(&VtErrorSetCallback); // +0x20
        vt[5] = reinterpret_cast<const void*>(&VtErrorSetOptions);  // +0x28
        built = true;
    }
    return vt;
}

HRESULT WINAPI VtNetGetConnectivityHint(void* /*self*/, XNetworkingConnectivityHint* hint_out) {
    if (!hint_out) return E_POINTER;
    std::memset(hint_out, 0, sizeof(*hint_out));
    hint_out->networkConnectivityLevel = 0; // None (Offline)
    hint_out->networkInitialized = true;
    return S_OK;
}
HRESULT WINAPI VtNetQueryUdpPortAsync(void* /*self*/, XAsyncBlock* async) {
    return SandboxNetworkingQueryLocalUdpPortAsync(async);
}
HRESULT WINAPI VtNetQueryUdpPortResult(void* /*self*/, XAsyncBlock* async, std::uint16_t* port_out) {
    if (port_out) *port_out = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(async, nullptr, 0, nullptr, nullptr);
}
HRESULT WINAPI VtNetQuerySecurityAsync(void* /*self*/, const char* url, XAsyncBlock* async) {
    return SandboxNetworkingQuerySecurityForUrlAsync(async, url);
}
// AUD-30 (A30-03): the slots of the GDKX thunks (XCurl.dll calls +0x58..+0x80). Every request is refused offline;
// its result calls report the request's status.
HRESULT WINAPI VtNetQueryUdpPort(void* /*self*/, std::uint16_t* port_out) {
    if (!port_out) return E_POINTER;
    *port_out = 0;
    return HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE);
}
HRESULT WINAPI VtNetQuerySecurityUtf16Async(void* /*self*/, const wchar_t* url, XAsyncBlock* async) {
    std::string narrow;
    for (const wchar_t* c = url; c && *c; ++c) narrow.push_back(*c < 0x80 ? static_cast<char>(*c) : '?');
    return SandboxNetworkingQuerySecurityForUrlAsync(async, narrow.c_str());
}
HRESULT WINAPI VtNetQuerySecurityResultSize(void* /*self*/, XAsyncBlock* async, std::size_t* size_out) {
    if (size_out) *size_out = 0;
    return TaskQueueEngine::Instance().AsyncGetResultSize(async, size_out);
}
HRESULT WINAPI VtNetQuerySecurityResult(void* /*self*/, XAsyncBlock* async, std::size_t size, void* buffer, void** info_out,
                                        std::size_t* used) {
    if (info_out) *info_out = nullptr;
    if (used) *used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(async, nullptr, size, buffer, used);
}

const void* const* GetXNetworkingVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3]  = reinterpret_cast<const void*>(&VtNetQueryUdpPort);            // +0x18 QueryPreferredLocalUdpMultiplayerPort
        vt[4]  = reinterpret_cast<const void*>(&VtNetQueryUdpPortAsync);       // +0x20
        vt[5]  = reinterpret_cast<const void*>(&VtNetQueryUdpPortResult);      // +0x28
        vt[6]  = reinterpret_cast<const void*>(&VtRegisterNoEvent);            // +0x30 ...PortChanged
        vt[7]  = reinterpret_cast<const void*>(&VtUnregisterNoEvent);          // +0x38
        vt[8]  = reinterpret_cast<const void*>(&VtNetQuerySecurityAsync);      // +0x40 QuerySecurityInformationForUrlAsync
        vt[9]  = reinterpret_cast<const void*>(&VtNetQuerySecurityResultSize); // +0x48
        vt[10] = reinterpret_cast<const void*>(&VtNetQuerySecurityResult);     // +0x50
        vt[11] = reinterpret_cast<const void*>(&VtNetQuerySecurityUtf16Async); // +0x58 (Utf16)
        vt[12] = reinterpret_cast<const void*>(&VtNetQuerySecurityResultSize); // +0x60
        vt[13] = reinterpret_cast<const void*>(&VtNetQuerySecurityResult);     // +0x68
        vt[15] = reinterpret_cast<const void*>(&VtNetGetConnectivityHint);     // +0x78
        vt[16] = reinterpret_cast<const void*>(&VtRegisterNoEvent);            // +0x80 RegisterConnectivityHintChanged
        vt[17] = reinterpret_cast<const void*>(&VtUnregisterNoEvent);          // +0x88
        built = true;
    }
    return vt;
}

struct DisplayHdrModeInfo {
    float min_tone_map_luminance, max_tone_map_luminance, max_full_frame_tone_map_luminance;
};
static_assert(sizeof(DisplayHdrModeInfo) == 12);

std::uint32_t WINAPI VtDisplayTryEnableHdrMode(void*, std::uint32_t, DisplayHdrModeInfo* info) {
    if (info) *info = {};
    return 2u; // XDisplayHdrModeResult::Disabled. The desktop swap chain uses SDR.
}

const void* const* GetXDisplayVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[4] = reinterpret_cast<const void*>(&VtDisplayTryEnableHdrMode); // +0x20 (0x1455DCE4D)
        built = true;
    }
    return vt;
}

// AUD-30 (A30-03): provider F4FAF4D4 is persistent local storage (GDKX thunks; the title calls +0x20 and +0x28).
// Before, both slots returned the device type (7) and left the path and space unwritten. The path is the console's
// "T:\", which the VFS maps into the sandbox; the quota is the title's <PersistentLocalStorage><SizeMB>.
constexpr char kPlsPath[] = "T:\\";
std::uint64_t PlsQuotaBytes() {
    static const std::uint64_t quota = [] {
        std::uint64_t mb = 0;
        const std::wstring config = xsx::vfs::ResolveVfsPath(L"G:\\MicrosoftGame.config", false);
        if (FILE* f = _wfopen(config.c_str(), L"rb")) {
            std::string text;
            char chunk[4096];
            for (std::size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) text.append(chunk, n);
            std::fclose(f);
            const auto pls = text.find("<PersistentLocalStorage>");
            const auto size = pls == std::string::npos ? std::string::npos : text.find("<SizeMB>", pls);
            if (size != std::string::npos) mb = std::strtoull(text.c_str() + size + 8, nullptr, 10);
        }
        if (!mb) XSX_LOG_WARN("PLS", "MicrosoftGame.config names no PersistentLocalStorage size; the quota is 0");
        return mb << 20;
    }();
    return quota;
}
HRESULT WINAPI VtPlsGetPathSize(void* /*self*/, std::size_t* size_out) {
    if (!size_out) return E_POINTER;
    *size_out = sizeof(kPlsPath);
    return S_OK;
}
HRESULT WINAPI VtPlsGetPath(void* /*self*/, std::size_t size, char* path, std::size_t* used) {
    if (used) *used = sizeof(kPlsPath);
    if (!path || size < sizeof(kPlsPath)) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(path, kPlsPath, sizeof(kPlsPath));
    return S_OK;
}
struct PlsSpaceInfo {
    std::uint64_t availableFreeBytes, totalFreeBytes, usedBytes, totalBytes;
};
static_assert(sizeof(PlsSpaceInfo) == 32);
HRESULT WINAPI VtPlsGetSpaceInfo(void* /*self*/, PlsSpaceInfo* info) {
    if (!info) return E_POINTER;
    *info = {};
    const std::wstring mapped = xsx::vfs::ResolveVfsPath(L"T:\\", true);
    const bool sandboxed = mapped != L"T:\\"; // without a VFS mapping no host drive is scanned
    const std::filesystem::path root = mapped;
    std::error_code ec;
    std::uint64_t used = 0;
    if (sandboxed) {
        std::filesystem::create_directories(root, ec);
        for (std::filesystem::recursive_directory_iterator it(root, ec), end; it != end && !ec; it.increment(ec))
            if (it->is_regular_file(ec)) used += it->file_size(ec);
    }
    ULARGE_INTEGER disk_free{};
    if (sandboxed) (void)GetDiskFreeSpaceExW(root.c_str(), &disk_free, nullptr, nullptr);
    info->totalBytes = PlsQuotaBytes();
    info->usedBytes = used;
    info->totalFreeBytes = info->totalBytes > used ? info->totalBytes - used : 0u;
    info->availableFreeBytes = (std::min)(info->totalFreeBytes, static_cast<std::uint64_t>(disk_free.QuadPart));
    return S_OK;
}
const void* const* GetGameEnvVtable() {
    static const void* vt[96]{};
    static bool built = false;
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    if (!built) {
        std::memcpy(vt, GetFallbackVtable(), sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtPlsGetPathSize);  // +0x18 XPersistentLocalStorageGetPathSize
        vt[4] = reinterpret_cast<const void*>(&VtPlsGetPath);      // +0x20 XPersistentLocalStorageGetPath
        vt[5] = reinterpret_cast<const void*>(&VtPlsGetSpaceInfo); // +0x28 XPersistentLocalStorageGetSpaceInfo
        built = true;
    }
    return vt;
}

} // namespace

// ---------------------------------------------------------------------------
// Öffentliche Sandbox-APIs & Lifecycle
// ---------------------------------------------------------------------------
HRESULT InitializeSandboxRuntime(std::uint64_t /*api_version*/,
                                 std::uint64_t /*min_version*/,
                                 std::uint64_t /*options*/,
                                 void* /*extra*/) {
    std::lock_guard<std::mutex> lock(g_rt_mutex);
    g_rt_initialized = true;
    ++g_rt_init_refs;
    TaskQueueEngine::Instance().Initialize();
    return S_OK;
}

void UninitializeSandboxRuntime() {
    bool should_shutdown = false;
    {
        std::lock_guard<std::mutex> lock(g_rt_mutex);
        if (g_rt_init_refs > 0) {
            --g_rt_init_refs;
        }
        if (g_rt_init_refs == 0 && g_rt_initialized) {
            g_rt_initialized = false;
            should_shutdown = true;
        }
    }
    if (should_shutdown) {
        TaskQueueEngine::Instance().Shutdown();
    }
}

bool IsSandboxRuntimeInitialized() {
    std::lock_guard<std::mutex> lock(g_rt_mutex);
    return g_rt_initialized;
}

HRESULT QuerySandboxApiImpl(const GUID* provider_guid, REFIID iid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    *ppv = nullptr;
    if (!provider_guid) return E_INVALIDARG;
    if (!IsSandboxRuntimeInitialized()) TaskQueueEngine::Instance().Initialize();

    static const void* const gamertag_methods[] = {
        reinterpret_cast<const void*>(&BaseQi), reinterpret_cast<const void*>(&BaseAddRef),
        reinterpret_cast<const void*>(&BaseRelease), reinterpret_cast<const void*>(&VtUserGetGamertag)
    };
    static Provider services[] = {
        {kGuidAsyncTaskQueue, "XAsyncTaskQueue", GetAsyncTaskQueueVtable()},
        {kGuidXUser, "XUser", GetXUserVtable(), {{kIidUserGamertag, gamertag_methods}}},
        {kGuidXStore, "XStore", GetXStoreVtable(), {{kIidXStore}, {kIidXStoreEx}}},
        {kGuidXGameSave, "XGameSave", GetGameSaveVtable(GetFallbackVtable()), {{kIidXGameSave}}},
        {kGuidXPackage, "XPackage", GetXPackageVtable(), {{kIidXPackage}}},
        {kGuidXSystem, "XSystem", GetXSystemVtable(), {{kIidXSystem}}},
        {kGuidXAnalytics, "XAnalytics", GetXAnalyticsVtable()},
        {kGuidXGameTitle, "XGameTitle", GetXGameTitleVtable(), {{kIidXGameTitle}}},
        {kGuidXThread, "XThread", GetXThreadVtable()},
        {kGuidXError, "XError", GetXErrorVtable()},
        {kGuidXNetworking, "XNetworking", GetXNetworkingVtable(), {{kIidXNetworking}}},
        {kGuidGameEnv, "GameEnvironment", GetGameEnvVtable(), {{kIidGameEnv}}},
        {kGuidXDisplay, "XDisplay", GetXDisplayVtable(), {{kIidXDisplay}}},
        {kGuidXGameUi, "XGameUi", GetFallbackVtable(), {{kIidXGameUi}}},
        {kGuidXAccessibility, "XAccessibility", GetXAccessibilityVtable(GetFallbackVtable()), {{kIidXAccessibility}}},
        {kGuidXGameApp, "XGameApplication", GetXGameAppVtable()},
        {kGuidXAppCapture1, "XAppCapture", GetFallbackVtable(), {{kIidXAppCapture}}},
        {kGuidXAppCapture2, "XAppBroadcast", GetXAppBroadcastVtable()},
        {kGuidXGameEvent, "XGameEvent", GetFallbackVtable()},
        {kGuidXGameStream, "XGameStreaming", GetFallbackVtable()},
        {kGuidXGameInvite, "XGameInvite", GetXGameInviteVtable()},
        {kGuidUnknown7D82, "XStoreCatalogExt", GetFallbackVtable()},
        {kGuidUnknown95FD, "XAppCaptureExt2", GetFallbackVtable()},
    };
    for (auto& service : services) {
        if (GuidEqual(provider_guid, service.id)) return service.Query(iid, ppv);
    }
    XSX_LOG_WARN("QueryApiImpl", "Unknown provider " + GuidToString(provider_guid));
    return E_NOINTERFACE;
}

// XSystemGetConsoleId: the buffer must hold XSystemConsoleIdBytes.
HRESULT SandboxGetConsoleId(std::size_t id_size, char* id_out, std::size_t* used_out) {
    if (used_out) *used_out = sizeof(kConsoleIdStr);
    if (!id_out || id_size < kConsoleIdBytes) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(id_out, kConsoleIdStr, sizeof(kConsoleIdStr));
    return S_OK;
}

std::uint32_t SandboxGetDeviceType() {
    return 0x07u; // XSystemDeviceType::XboxScarlettAnaconda
}

HRESULT SandboxStoreQueryGameLicenseAsync(XStoreContextHandle ctx, XAsyncBlock* async) {
    return VtStoreQueryGameLicenseAsync(nullptr, ctx, async);
}

HRESULT SandboxUserGetTokenAndSignatureAsync(XUserHandle user,
                                             std::uint32_t options,
                                             const char* method,
                                             const char* url,
                                             std::size_t hdr_cnt,
                                             const void* hdrs,
                                             std::size_t body_sz,
                                             const void* body,
                                             XAsyncBlock* async) {
    return VtUserGetTokenAndSigAsync(nullptr, user, options, method, url, hdr_cnt, hdrs, body_sz, body, async);
}

HRESULT SandboxUserResolvePrivilegeWithUiAsync(XUserHandle user,
                                               std::uint32_t options,
                                               std::uint32_t privilege,
                                               XAsyncBlock* async) {
    return VtUserResolvePrivAsync(nullptr, user, options, privilege, async);
}

HRESULT SandboxNetworkingQueryLocalUdpPortAsync(XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &SandboxNetworkingQueryLocalUdpPortAsync,
        "XNetworkingQueryPreferredLocalUdpMultiplayerPortAsync",
        HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE), nullptr, 0);
}

HRESULT SandboxNetworkingQuerySecurityForUrlAsync(XAsyncBlock* async, const char* url) {
    if (!async) return E_INVALIDARG;
    XSX_LOG_INFO("NET_GUARD", std::string("Blocked XNetworkingQuerySecurityInformationForUrlAsync: ") + (url ? url : "<null>"));
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &SandboxNetworkingQuerySecurityForUrlAsync,
        "XNetworkingQuerySecurityInformationForUrlAsync",
        HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE), nullptr, 0);
}

HRESULT SandboxCompleteAsyncSimple(XAsyncBlock* async, HRESULT result) {
    if (!async) return E_INVALIDARG;
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &SandboxCompleteAsyncSimple, "SandboxCompleteAsyncSimple", result, nullptr, 0);
}

} // namespace xsx::xgr
