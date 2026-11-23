#pragma once

#include "shims/xgameruntime/xgr_types.h"

namespace xsx::xgr {

// Löst eine QueryApiImpl-Anfrage gegen alle 20 bekannten Provider-GUIDs der XSX/GDK-Laufzeit auf
HRESULT QuerySandboxApiImpl(const GUID* provider_guid, REFIID iid, void** ppv);

// Zentrale Lifecycle-Steuerung für InitializeApiImpl* / UninitializeApiImpl
HRESULT InitializeSandboxRuntime(std::uint64_t api_version,
                                 std::uint64_t min_version,
                                 std::uint64_t options,
                                 void* extra);
void UninitializeSandboxRuntime();
bool IsSandboxRuntimeInitialized();

// Direkte Hilfsfunktionen für die 22 benannten C-Exporte in xgameruntime.dll
HRESULT SandboxGetConsoleId(std::size_t id_size, char* id_out, std::size_t* used_out);
std::uint32_t SandboxGetDeviceType();
HRESULT SandboxStoreQueryGameLicenseAsync(XStoreContextHandle ctx, XAsyncBlock* async);
HRESULT SandboxUserGetTokenAndSignatureAsync(XUserHandle user,
                                             std::uint32_t options,
                                             const char* method,
                                             const char* url,
                                             std::size_t hdr_cnt,
                                             const void* hdrs,
                                             std::size_t body_sz,
                                             const void* body,
                                             XAsyncBlock* async);
HRESULT SandboxUserResolvePrivilegeWithUiAsync(XUserHandle user,
                                               std::uint32_t options,
                                               std::uint32_t privilege,
                                               XAsyncBlock* async);
HRESULT SandboxNetworkingQueryLocalUdpPortAsync(XAsyncBlock* async);
HRESULT SandboxNetworkingQuerySecurityForUrlAsync(XAsyncBlock* async, const char* url);
HRESULT SandboxCompleteAsyncSimple(XAsyncBlock* async, HRESULT result);

} // namespace xsx::xgr
