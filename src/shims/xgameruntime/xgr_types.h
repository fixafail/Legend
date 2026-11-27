#pragma once

#include <windows.h>
#include <unknwn.h>

#include <cstddef>
#include <cstdint>

namespace xsx::xgr {

// GDK-spezifische Fehler-HRESULTs (verifiziert via game_scarlett_master.exe & System32\xgameruntime.dll)
inline constexpr HRESULT kErrGameRuntimeNotInitialized = static_cast<HRESULT>(0x89240100u);
inline constexpr HRESULT kErrGameRuntimeDllNotFound    = static_cast<HRESULT>(0x89240101u);
inline constexpr HRESULT kErrGameRuntimeVersionMismatch = static_cast<HRESULT>(0x8924010Au);
inline constexpr HRESULT kErrGameRuntimeInvalidHandle  = static_cast<HRESULT>(0x8924010Cu);

inline constexpr HRESULT kErrGameSaveNotInitialized    = static_cast<HRESULT>(0x89245100u);
inline constexpr HRESULT kErrGameSaveContainerNotInSync = static_cast<HRESULT>(0x89245102u);
inline constexpr HRESULT kErrGameSaveBlobNotFound      = static_cast<HRESULT>(0x89245103u);
inline constexpr HRESULT kErrGameSaveOutOfLocalStorage = static_cast<HRESULT>(0x89245107u);
inline constexpr HRESULT kErrGameSaveInvalidContainerName = static_cast<HRESULT>(0x89245106u);

inline constexpr std::uint32_t kGameTitleId = 0x7952987Au;
inline constexpr char kGameStoreId[] = "9NL3WWNZLZZN";
inline constexpr char kPackageFullId[] = "RockstarGamesInc.28872443D20A7_1.0.2.1_x64__8wekyb3d8bbwe";
// XSystem buffer sizes (XSystemConsoleIdBytes, XSystemXboxLiveSandboxIdMaxBytes,
// XSystemAppSpecificDeviceIdBytes) as the title passes them: XSystem +0x18 with 0x27
// (game_scarlett_master.exe 0x145b13970), +0x20 with 0x10 (0x142214040) and +0x28 with 0x2d (0x145b138f0).
inline constexpr std::size_t kConsoleIdBytes = 39;
inline constexpr std::size_t kXboxLiveSandboxIdMaxBytes = 16;
inline constexpr std::size_t kAppSpecificDeviceIdBytes = 45;
// Retail consoles report an all-zero console ID placeholder (GDK XSystemGetConsoleId).
inline constexpr char kConsoleIdStr[] = "00000000.00000000.00000000.00000000";
inline constexpr char kSandboxIdStr[] = "RETAIL";
inline constexpr char kAppSpecificDeviceIdStr[] = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA="; // 44 chars + NUL
static_assert(sizeof(kConsoleIdStr) <= kConsoleIdBytes);
static_assert(sizeof(kSandboxIdStr) <= kXboxLiveSandboxIdMaxBytes);
static_assert(sizeof(kAppSpecificDeviceIdStr) == kAppSpecificDeviceIdBytes);
inline constexpr std::int64_t kGameSaveQuotaBytes   = 2048LL * 1024LL * 1024LL; // 2048 MB

struct XTaskQueueObject;
struct XTaskQueuePortObject;
using XTaskQueueHandle     = XTaskQueueObject*;
using XTaskQueuePortHandle = XTaskQueuePortObject*;
using XUserHandle          = struct XUserObject*;
using XStoreContextHandle  = struct XStoreContextObject*;
using XStoreLicenseHandle  = struct XStoreLicenseObject*;
using XGameSaveProviderHandle  = struct XGameSaveProviderObject*;
using XGameSaveContainerHandle = struct XGameSaveContainerObject*;
using XGameSaveUpdateHandle    = struct XGameSaveUpdateObject*;
using XPackageMountHandle      = struct XPackageMountObject*;

struct XTaskQueueRegistrationToken {
    std::uint64_t token = 0;
};

enum class XTaskQueueDispatchMode : std::uint32_t {
    Manual               = 0,
    ThreadPool           = 1,
    SerializedThreadPool = 2,
    Immediate            = 3,
};

enum class XTaskQueuePort : std::uint32_t {
    Work       = 0,
    Completion = 1,
};

enum class XAsyncOp : std::uint32_t {
    Begin     = 0,
    DoWork    = 1,
    GetResult = 2,
    Cancel    = 3,
    Cleanup   = 4,
};

struct XAsyncBlock;
using XAsyncCompletionRoutine   = void(CALLBACK*)(XAsyncBlock* async);
using XAsyncWork                = HRESULT(CALLBACK*)(XAsyncBlock* async);
using XTaskQueueCallback        = void(CALLBACK*)(void* context, bool canceled);
using XTaskQueueTerminatedCallback = void(CALLBACK*)(void* context);
using XTaskQueueMonitorCallback = void(CALLBACK*)(void* context, XTaskQueueHandle queue, XTaskQueuePort port);

struct XAsyncBlock {
    XTaskQueueHandle queue;
    void* context;
    XAsyncCompletionRoutine callback;
    unsigned char internal[sizeof(void*) * 4];
};
static_assert(sizeof(XAsyncBlock) == 56, "XAsyncBlock must match GDK x64 layout");

struct XAsyncProviderData {
    XAsyncBlock* async;
    std::size_t bufferSize;
    void* buffer;
    void* context;
};
using XAsyncProvider = HRESULT(CALLBACK*)(XAsyncOp op, const XAsyncProviderData* data);

struct XUserLocalId {
    std::uint64_t value;
};
static_assert(sizeof(XUserLocalId) == 8);

#pragma warning(push)
#pragma warning(disable : 4201)
struct XVersion {
    union {
        struct {
            std::uint16_t major;
            std::uint16_t minor;
            std::uint16_t build;
            std::uint16_t revision;
        };
        std::uint64_t Value;
    };
};
#pragma warning(pop)
static_assert(sizeof(XVersion) == 8);

struct XSystemAnalyticsInfo {
    XVersion osVersion;
    XVersion hostingOsVersion;
    char family[64];
    char form[64];
};
static_assert(sizeof(XSystemAnalyticsInfo) == 144, "XSystemAnalyticsInfo must be 144 bytes");

struct XStoreGameLicense {
    char skuStoreId[18];
    bool isActive;
    bool isTrialOwnedByThisUser;
    bool isDiscLicense;
    bool isTrial;
    std::uint32_t trialTimeRemainingInSeconds;
    char trialUniqueId[64];
    std::int64_t expirationDate;
};

struct XGameSaveContainerInfo {
    const char* name;
    const char* displayName;
    std::uint32_t blobCount;
    std::uint64_t totalSize;
    std::int64_t lastModifiedTime;
    bool needsSync;
};

struct XGameSaveBlobInfo {
    const char* name;
    std::uint32_t size;
};

struct XGameSaveBlob {
    XGameSaveBlobInfo info;
    std::uint8_t* data;
};

struct XUserGetTokenAndSignatureData {
    std::size_t tokenSize;
    std::size_t signatureSize;
    const char* token;
    const char* signature;
};

struct XUserGetTokenAndSignatureUtf16Data {
    std::size_t tokenCount;
    std::size_t signatureCount;
    const wchar_t* token;
    const wchar_t* signature;
};

struct XNetworkingConnectivityHint {
    std::uint32_t networkConnectivityLevel; // 0 = None
    std::uint32_t networkCost;
    std::uint32_t ianaInterfaceType;
    bool networkInitialized;
    bool approachingDataLimit;
    bool overDataLimit;
    bool roaming;
};

struct XPackageChunkSelector {
    std::uint32_t type;
    const char* data;
};

struct XPackageDetails {
    const char* packageIdentifier;
    XVersion version;
    std::uint32_t kind; // 0 = Game, 1 = Content
    const char* displayName;
    const char* description;
    const char* publisher;
    const char* storeId;
    bool installing;
    std::uint32_t index;
    std::uint32_t count;
    std::uint32_t ageLimit;
};

} // namespace xsx::xgr
