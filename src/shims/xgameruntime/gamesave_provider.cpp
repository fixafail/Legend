#include "shims/xgameruntime/gamesave_provider.h"
#include "shims/xgameruntime/task_queue.h"
#include "common/logger.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xsx::xgr {

struct XGameSaveProviderObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::uint64_t magic = 0x58475350524F5631ULL;
    std::filesystem::path root_dir;
};

struct XGameSaveContainerObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::uint64_t magic = 0x584753434F4E5431ULL;
    XGameSaveProviderObject* provider = nullptr;
    std::string name;
    std::filesystem::path dir;
};

struct XGameSaveUpdateObject {
    std::atomic<std::uint32_t> ref_count{1};
    std::uint64_t magic = 0x5847535550443131ULL;
    XGameSaveContainerObject* container = nullptr;
    std::mutex mutex;
    std::string display_name;
    struct PendingOp {
        bool is_delete = false;
        std::string blob_name;
        std::vector<std::uint8_t> data;
    };
    std::vector<PendingOp> ops;
};

namespace {

bool EqualsIgnoreCaseAscii(const std::string& a, const char* b) {
    const std::size_t blen = std::strlen(b);
    if (a.size() != blen) return false;
    for (std::size_t i = 0; i < blen; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::mutex g_save_io_mutex;

void ProviderRelease(XGameSaveProviderObject* p) {
    if (p && p->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete p;
    }
}

void ContainerRelease(XGameSaveContainerObject* c) {
    if (c && c->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        ProviderRelease(c->provider);
        delete c;
    }
}

void UpdateRelease(XGameSaveUpdateObject* u) {
    if (u && u->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        ContainerRelease(u->container);
        delete u;
    }
}

std::int64_t ComputeUsedBytesLocked(const std::filesystem::path& root) {
    std::error_code ec;
    if (!std::filesystem::exists(root, ec)) return 0;
    std::int64_t total = 0;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec)) {
            total += static_cast<std::int64_t>(entry.file_size(ec));
        }
    }
    return total;
}

std::filesystem::path BlobFilePath(const std::filesystem::path& container_dir, const std::string& blob_name) {
    return container_dir / (blob_name + ".blob");
}

std::int64_t FileTimeToUnix(std::filesystem::file_time_type ftime) {
    const auto sctp = std::chrono::clock_cast<std::chrono::system_clock>(ftime);
    return std::chrono::duration_cast<std::chrono::seconds>(sctp.time_since_epoch()).count();
}

struct MetaInfo {
    std::string display_name;
    std::unordered_map<std::string, std::string> blob_names;
};

MetaInfo ReadContainerMetaLocked(const std::filesystem::path& dir, const std::string& fallback_name) {
    MetaInfo info;
    info.display_name = fallback_name;
    std::ifstream in(dir / "_container.meta", std::ios::in);
    if (!in.is_open()) return info;
    std::string line;
    if (std::getline(in, line) && !line.empty()) {
        info.display_name = line;
    }
    while (std::getline(in, line)) {
        if (!line.empty()) {
            info.blob_names[line] = line;
        }
    }
    return info;
}

void WriteContainerMetaLocked(const std::filesystem::path& dir, const MetaInfo& info) {
    std::ofstream out(dir / "_container.meta", std::ios::out | std::ios::trunc);
    if (!out.is_open()) return;
    out << info.display_name << "\n";
    for (const auto& kv : info.blob_names) {
        out << kv.first << "\n";
    }
}

struct ContainerDiskStats {
    std::string name;
    std::string display_name;
    std::uint32_t blob_count = 0;
    std::uint64_t total_size = 0;
    std::int64_t last_modified = 0;
};

bool GatherContainerStatsLocked(const std::filesystem::path& root,
                                const std::string& container_name,
                                ContainerDiskStats& out) {
    if (!IsSafeSaveComponentName(container_name.c_str())) return false;
    const auto dir = root / container_name;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return false;
    }
    const auto meta = ReadContainerMetaLocked(dir, container_name);
    out.name = container_name;
    out.display_name = meta.display_name;
    out.blob_count = 0;
    out.total_size = 0;
    out.last_modified = FileTimeToUnix(std::filesystem::last_write_time(dir, ec));

    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (!entry.is_regular_file(ec)) continue;
        const auto fn = entry.path().filename().string();
        if (fn.size() > 5 && fn.compare(fn.size() - 5, 5, ".blob") == 0) {
            ++out.blob_count;
            out.total_size += static_cast<std::uint64_t>(entry.file_size(ec));
        }
    }
    return true;
}

HRESULT ExecuteSubmitUpdate(XGameSaveUpdateObject* u) {
    if (!u || !u->container || !u->container->provider) return E_INVALIDARG;
    std::string display_name_copy;
    std::vector<XGameSaveUpdateObject::PendingOp> ops_copy;
    {
        std::lock_guard<std::mutex> ulock(u->mutex);
        display_name_copy = u->display_name;
        ops_copy = u->ops;
    }

    std::lock_guard<std::mutex> lock(g_save_io_mutex);
    const auto& root = u->container->provider->root_dir;
    const auto& dir  = u->container->dir;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);

    std::int64_t used = ComputeUsedBytesLocked(root);
    for (const auto& op : ops_copy) {
        if (!IsSafeSaveComponentName(op.blob_name.c_str())) {
            return E_INVALIDARG;
        }
        const auto bpath = BlobFilePath(dir, op.blob_name);
        const std::int64_t existing_sz = std::filesystem::exists(bpath, ec)
                                             ? static_cast<std::int64_t>(std::filesystem::file_size(bpath, ec))
                                             : 0;
        if (op.is_delete) {
            used -= existing_sz;
        } else {
            used = used - existing_sz + static_cast<std::int64_t>(op.data.size());
        }
    }
    if (used > kGameSaveQuotaBytes) {
        return kErrGameSaveOutOfLocalStorage;
    }

    MetaInfo meta = ReadContainerMetaLocked(dir, u->container->name);
    if (!display_name_copy.empty()) {
        meta.display_name = display_name_copy;
    }
    for (const auto& op : ops_copy) {
        const auto bpath = BlobFilePath(dir, op.blob_name);
        if (op.is_delete) {
            std::filesystem::remove(bpath, ec);
            meta.blob_names.erase(op.blob_name);
        } else {
            const auto tmp_path = dir / (op.blob_name + ".blob.tmp");
            {
                std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
                if (!out.is_open()) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
                if (!op.data.empty()) {
                    out.write(reinterpret_cast<const char*>(op.data.data()),
                              static_cast<std::streamsize>(op.data.size()));
                }
                out.flush();
                if (!out.good()) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
            }
            std::filesystem::rename(tmp_path, bpath, ec);
            if (ec) {
                std::filesystem::copy_file(tmp_path, bpath, std::filesystem::copy_options::overwrite_existing, ec);
                std::filesystem::remove(tmp_path, ec);
                if (ec) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
            }
            meta.blob_names[op.blob_name] = op.blob_name;
        }
    }
    WriteContainerMetaLocked(dir, meta);
    return S_OK;
}

HRESULT PackReadBlobsToBuffer(const std::filesystem::path& dir,
                              const std::vector<std::string>& names,
                              std::size_t out_buf_size,
                              void* out_buf,
                              std::uint32_t* out_count) {
    if (out_count) *out_count = 0;
    if (names.empty()) return S_OK;

    std::vector<std::vector<std::uint8_t>> payloads(names.size());
    {
        std::lock_guard<std::mutex> lock(g_save_io_mutex);
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (!IsSafeSaveComponentName(names[i].c_str())) return E_INVALIDARG;
            const auto bpath = BlobFilePath(dir, names[i]);
            std::error_code ec;
            if (!std::filesystem::exists(bpath, ec)) {
                return kErrGameSaveBlobNotFound;
            }
            const auto fsz = std::filesystem::file_size(bpath, ec);
            if (ec) return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
            payloads[i].resize(static_cast<std::size_t>(fsz));
            if (fsz > 0) {
                std::ifstream in(bpath, std::ios::binary);
                if (!in.is_open()) return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
                in.read(reinterpret_cast<char*>(payloads[i].data()), static_cast<std::streamsize>(fsz));
                if (!in.good()) return HRESULT_FROM_WIN32(ERROR_READ_FAULT);
            }
        }
    }

    const std::size_t header_bytes = names.size() * sizeof(XGameSaveBlob);
    std::size_t needed = header_bytes;
    for (std::size_t i = 0; i < names.size(); ++i) {
        needed += names[i].size() + 1;
        needed = (needed + 7u) & ~std::size_t{7u};
        needed += payloads[i].size();
        needed = (needed + 7u) & ~std::size_t{7u};
    }

    if (!out_buf || out_buf_size < needed) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

    auto* base = static_cast<std::uint8_t*>(out_buf);
    auto* structs = reinterpret_cast<XGameSaveBlob*>(base);
    std::size_t cursor = header_bytes;

    for (std::size_t i = 0; i < names.size(); ++i) {
        char* name_dst = reinterpret_cast<char*>(base + cursor);
        std::memcpy(name_dst, names[i].c_str(), names[i].size() + 1);
        cursor += names[i].size() + 1;
        cursor = (cursor + 7u) & ~std::size_t{7u};

        std::uint8_t* data_dst = base + cursor;
        if (!payloads[i].empty()) {
            std::memcpy(data_dst, payloads[i].data(), payloads[i].size());
        }
        cursor += payloads[i].size();
        cursor = (cursor + 7u) & ~std::size_t{7u};

        structs[i].info.name = name_dst;
        structs[i].info.size = static_cast<std::uint32_t>(payloads[i].size());
        structs[i].data      = data_dst;
    }

    if (out_count) *out_count = static_cast<std::uint32_t>(names.size());
    return S_OK;
}

// ---------- Vtable Functions for 704C3F58-E629-4CC2-B197-30511B996FE2 ----------

void TraceSaveCall(const char* operation) {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_TASKS", nullptr, 0) != 0;
    if (!enabled) return;
    static std::atomic<unsigned> calls{};
    if (calls.fetch_add(1, std::memory_order_relaxed) < 192)
        XSX_LOG_INFO("XGameSave", operation);
}

HRESULT WINAPI GsInitializeProvider(void* /*self*/,
                                    XUserHandle /*user*/,
                                    const char* /*scid*/,
                                    bool /*sync_on_demand*/,
                                    XGameSaveProviderHandle* provider_out) {
    if (!provider_out) return E_POINTER;
    auto* p = new XGameSaveProviderObject();
    p->root_dir = GetSaveRootDirectory();
    std::error_code ec;
    std::filesystem::create_directories(p->root_dir, ec);
    *provider_out = p;
    XSX_LOG_INFO("XGameSave", "Initialized local provider at " + p->root_dir.string());
    return S_OK;
}

HRESULT WINAPI GsInitializeProviderAsync(void* self,
                                         XUserHandle user,
                                         const char* scid,
                                         bool sync_on_demand,
                                         XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    XGameSaveProviderHandle p = nullptr;
    const HRESULT hr = GsInitializeProvider(self, user, scid, sync_on_demand, &p);
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &GsInitializeProviderAsync, "XGameSaveInitializeProviderAsync", hr, &p, sizeof(p));
}

HRESULT WINAPI GsInitializeProviderResult(void* /*self*/,
                                          XAsyncBlock* async,
                                          XGameSaveProviderHandle* provider_out) {
    if (!provider_out) return E_POINTER;
    std::size_t used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &GsInitializeProviderAsync, sizeof(*provider_out), provider_out, &used);
}

void WINAPI GsCloseProvider(void* /*self*/, XGameSaveProviderHandle provider) {
    TraceSaveCall("GsCloseProvider");
    ProviderRelease(provider);
}

HRESULT WINAPI GsGetRemainingQuota(void* /*self*/,
                                   XGameSaveProviderHandle provider,
                                   std::int64_t* remaining_out) {
    TraceSaveCall("GsGetRemainingQuota");
    if (!provider || !remaining_out) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(g_save_io_mutex);
    const std::int64_t used = ComputeUsedBytesLocked(provider->root_dir);
    *remaining_out = (std::max)(std::int64_t{0}, kGameSaveQuotaBytes - used);
    return S_OK;
}

HRESULT WINAPI GsGetRemainingQuotaAsync(void* self,
                                        XGameSaveProviderHandle provider,
                                        XAsyncBlock* async) {
    TraceSaveCall("GsGetRemainingQuotaAsync");
    if (!async || !provider) return E_INVALIDARG;
    std::int64_t rem = 0;
    const HRESULT hr = GsGetRemainingQuota(self, provider, &rem);
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &GsGetRemainingQuotaAsync, "XGameSaveGetRemainingQuotaAsync", hr, &rem, sizeof(rem));
}

HRESULT WINAPI GsGetRemainingQuotaResult(void* /*self*/,
                                         XAsyncBlock* async,
                                         std::int64_t* remaining_out) {
    TraceSaveCall("GsGetRemainingQuotaResult");
    if (!remaining_out) return E_POINTER;
    std::size_t used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &GsGetRemainingQuotaAsync, sizeof(*remaining_out), remaining_out, &used);
}

HRESULT WINAPI GsDeleteContainer(void* /*self*/,
                                 XGameSaveProviderHandle provider,
                                 const char* container_name) {
    if (!provider || !IsSafeSaveComponentName(container_name)) {
        return kErrGameSaveInvalidContainerName;
    }
    std::lock_guard<std::mutex> lock(g_save_io_mutex);
    std::error_code ec;
    const auto dir = provider->root_dir / container_name;
    if (!std::filesystem::exists(dir, ec)) {
        return S_OK;
    }
    std::filesystem::remove_all(dir, ec);
    return ec ? HRESULT_FROM_WIN32(ERROR_WRITE_FAULT) : S_OK;
}

HRESULT WINAPI GsDeleteContainerAsync(void* self,
                                      XGameSaveProviderHandle provider,
                                      const char* container_name,
                                      XAsyncBlock* async) {
    if (!async || !provider) return E_INVALIDARG;
    const HRESULT hr = GsDeleteContainer(self, provider, container_name);
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &GsDeleteContainerAsync, "XGameSaveDeleteContainerAsync", hr, nullptr, 0);
}

HRESULT WINAPI GsDeleteContainerResult(void* /*self*/, XAsyncBlock* async) {
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &GsDeleteContainerAsync, 0, nullptr, nullptr);
}

using ContainerInfoCallback = bool(CALLBACK*)(const XGameSaveContainerInfo* info, void* context);
using BlobInfoCallback      = bool(CALLBACK*)(const XGameSaveBlobInfo* info, void* context);

HRESULT WINAPI GsGetContainerInfo(void* /*self*/,
                                  XGameSaveProviderHandle provider,
                                  const char* container_name,
                                  void* context,
                                  ContainerInfoCallback callback) {
    TraceSaveCall("GsGetContainerInfo");
    if (!provider || !IsSafeSaveComponentName(container_name) || !callback) {
        return E_INVALIDARG;
    }
    ContainerDiskStats st;
    {
        std::lock_guard<std::mutex> lock(g_save_io_mutex);
        if (!GatherContainerStatsLocked(provider->root_dir, container_name, st)) {
            return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
        }
    }
    XGameSaveContainerInfo ci{};
    ci.name = st.name.c_str();
    ci.displayName = st.display_name.c_str();
    ci.blobCount = st.blob_count;
    ci.totalSize = st.total_size;
    ci.lastModifiedTime = st.last_modified;
    ci.needsSync = false;
    callback(&ci, context);
    return S_OK;
}

HRESULT WINAPI GsEnumerateContainerInfoByName(void* /*self*/,
                                              XGameSaveProviderHandle provider,
                                              const char* prefix,
                                              void* context,
                                              ContainerInfoCallback callback) {
    TraceSaveCall("GsEnumerateContainerInfoByName");
    if (!provider || !callback) return E_INVALIDARG;
    std::vector<ContainerDiskStats> list;
    {
        std::lock_guard<std::mutex> lock(g_save_io_mutex);
        std::error_code ec;
        if (std::filesystem::exists(provider->root_dir, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(provider->root_dir, ec)) {
                if (!entry.is_directory(ec)) continue;
                const auto cname = entry.path().filename().string();
                if (prefix && *prefix != '\0' && cname.rfind(prefix, 0) != 0) continue;
                ContainerDiskStats st;
                if (GatherContainerStatsLocked(provider->root_dir, cname, st)) {
                    list.push_back(std::move(st));
                }
            }
        }
    }
    if (GetEnvironmentVariableW(L"XSX_TRACE_TASKS", nullptr, 0))
        XSX_LOG_INFO("XGameSave", "Enumerated " + std::to_string(list.size()) + " local save containers");
    for (const auto& st : list) {
        XGameSaveContainerInfo ci{};
        ci.name = st.name.c_str();
        ci.displayName = st.display_name.c_str();
        ci.blobCount = st.blob_count;
        ci.totalSize = st.total_size;
        ci.lastModifiedTime = st.last_modified;
        ci.needsSync = false;
        if (!callback(&ci, context)) break;
    }
    return S_OK;
}

HRESULT WINAPI GsEnumerateContainerInfo(void* self,
                                        XGameSaveProviderHandle provider,
                                        void* context,
                                        ContainerInfoCallback callback) {
    TraceSaveCall("GsEnumerateContainerInfo");
    return GsEnumerateContainerInfoByName(self, provider, nullptr, context, callback);
}

HRESULT WINAPI GsCreateContainer(void* /*self*/,
                                 XGameSaveProviderHandle provider,
                                 const char* container_name,
                                 XGameSaveContainerHandle* container_out) {
    TraceSaveCall("GsCreateContainer");
    if (!provider || !container_out) return E_INVALIDARG;
    if (!IsSafeSaveComponentName(container_name)) {
        XSX_LOG_WARN("XGameSave", "Rejected unsafe container name");
        return kErrGameSaveInvalidContainerName;
    }
    const auto dir = provider->root_dir / container_name;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) return HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);

    provider->ref_count.fetch_add(1, std::memory_order_relaxed);
    auto* c = new XGameSaveContainerObject();
    c->provider = provider;
    c->name = container_name;
    c->dir = dir;
    *container_out = c;
    return S_OK;
}

void WINAPI GsCloseContainer(void* /*self*/, XGameSaveContainerHandle container) {
    TraceSaveCall("GsCloseContainer");
    ContainerRelease(container);
}

HRESULT WINAPI GsEnumerateBlobInfoByName(void* /*self*/,
                                         XGameSaveContainerHandle container,
                                         const char* prefix,
                                         void* context,
                                         BlobInfoCallback callback) {
    TraceSaveCall("GsEnumerateBlobInfoByName");
    if (!container || !callback) return E_INVALIDARG;
    std::vector<std::pair<std::string, std::uint32_t>> blobs;
    {
        std::lock_guard<std::mutex> lock(g_save_io_mutex);
        std::error_code ec;
        if (std::filesystem::exists(container->dir, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(container->dir, ec)) {
                if (!entry.is_regular_file(ec)) continue;
                const auto fn = entry.path().filename().string();
                if (fn.size() > 5 && fn.compare(fn.size() - 5, 5, ".blob") == 0) {
                    std::string bname = fn.substr(0, fn.size() - 5);
                    if (prefix && *prefix != '\0' && bname.rfind(prefix, 0) != 0) continue;
                    blobs.emplace_back(std::move(bname), static_cast<std::uint32_t>(entry.file_size(ec)));
                }
            }
        }
    }
    for (const auto& kv : blobs) {
        XGameSaveBlobInfo bi{};
        bi.name = kv.first.c_str();
        bi.size = kv.second;
        if (!callback(&bi, context)) break;
    }
    return S_OK;
}

HRESULT WINAPI GsEnumerateBlobInfo(void* self,
                                   XGameSaveContainerHandle container,
                                   void* context,
                                   BlobInfoCallback callback) {
    TraceSaveCall("GsEnumerateBlobInfo");
    return GsEnumerateBlobInfoByName(self, container, nullptr, context, callback);
}

HRESULT WINAPI GsReadBlobData(void* /*self*/,
                              XGameSaveContainerHandle container,
                              const char** blob_names,
                              std::uint32_t* count_of_blobs,
                              std::size_t blobs_size,
                              XGameSaveBlob* blob_data) {
    TraceSaveCall("GsReadBlobData");
    if (!container || !blob_names || !count_of_blobs) return E_INVALIDARG;
    const std::uint32_t cnt = *count_of_blobs;
    std::vector<std::string> names;
    names.reserve(cnt);
    for (std::uint32_t i = 0; i < cnt; ++i) {
        if (!blob_names[i]) return E_INVALIDARG;
        names.emplace_back(blob_names[i]);
    }
    return PackReadBlobsToBuffer(container->dir, names, blobs_size, blob_data, count_of_blobs);
}

struct ReadAsyncRequest {
    std::filesystem::path dir;
    std::vector<std::string> names;
};

static std::mutex g_read_async_mutex;
static std::unordered_map<XAsyncBlock*, ReadAsyncRequest> g_read_async_map;

HRESULT WINAPI GsReadBlobDataAsync(void* /*self*/,
                                   XGameSaveContainerHandle container,
                                   const char** blob_names,
                                   std::uint32_t count_of_blobs,
                                   XAsyncBlock* async) {
    TraceSaveCall("GsReadBlobDataAsync");
    if (!container || !blob_names || !async) return E_INVALIDARG;
    ReadAsyncRequest req;
    req.dir = container->dir;
    for (std::uint32_t i = 0; i < count_of_blobs; ++i) {
        if (!IsSafeSaveComponentName(blob_names[i])) return E_INVALIDARG;
        req.names.emplace_back(blob_names[i]);
    }
    {
        std::lock_guard<std::mutex> lock(g_read_async_mutex);
        g_read_async_map[async] = std::move(req);
    }
    const HRESULT hr = TaskQueueEngine::Instance().CompleteWithPayload(
        async, &GsReadBlobDataAsync, "XGameSaveReadBlobDataAsync", S_OK, nullptr, 0);
    if (FAILED(hr)) {
        std::lock_guard<std::mutex> lock(g_read_async_mutex);
        g_read_async_map.erase(async);
    }
    return hr;
}

HRESULT WINAPI GsReadBlobDataResult(void* /*self*/,
                                    XAsyncBlock* async,
                                    std::size_t blobs_size,
                                    XGameSaveBlob* blob_data,
                                    std::uint32_t* count_of_blobs) {
    TraceSaveCall("GsReadBlobDataResult");
    ReadAsyncRequest req;
    {
        std::lock_guard<std::mutex> lock(g_read_async_mutex);
        auto it = g_read_async_map.find(async);
        if (it == g_read_async_map.end()) return E_INVALIDARG;
        req = std::move(it->second);
        g_read_async_map.erase(it);
    }
    const HRESULT hr = TaskQueueEngine::Instance().AsyncGetResult(
        async, &GsReadBlobDataAsync, 0, nullptr, nullptr);
    if (FAILED(hr)) return hr;
    return PackReadBlobsToBuffer(req.dir, req.names, blobs_size, blob_data, count_of_blobs);
}

HRESULT WINAPI GsCreateUpdate(void* /*self*/,
                              XGameSaveContainerHandle container,
                              const char* display_name,
                              XGameSaveUpdateHandle* update_out) {
    TraceSaveCall("GsCreateUpdate");
    if (!container || !update_out) return E_INVALIDARG;
    container->ref_count.fetch_add(1, std::memory_order_relaxed);
    auto* u = new XGameSaveUpdateObject();
    u->container = container;
    u->display_name = (display_name && *display_name) ? display_name : container->name;
    *update_out = u;
    return S_OK;
}

void WINAPI GsCloseUpdate(void* /*self*/, XGameSaveUpdateHandle update) {
    TraceSaveCall("GsCloseUpdate");
    UpdateRelease(update);
}

HRESULT WINAPI GsSubmitBlobWrite(void* /*self*/,
                                 XGameSaveUpdateHandle update,
                                 const char* blob_name,
                                 const std::uint8_t* data,
                                 std::size_t size) {
    TraceSaveCall("GsSubmitBlobWrite");
    if (!update || !IsSafeSaveComponentName(blob_name)) return E_INVALIDARG;
    if (size > 0 && !data) return E_INVALIDARG;
    XGameSaveUpdateObject::PendingOp op;
    op.is_delete = false;
    op.blob_name = blob_name;
    if (size > 0) {
        op.data.assign(data, data + size);
    }
    std::lock_guard<std::mutex> lock(update->mutex);
    update->ops.push_back(std::move(op));
    return S_OK;
}

HRESULT WINAPI GsSubmitBlobDelete(void* /*self*/,
                                  XGameSaveUpdateHandle update,
                                  const char* blob_name) {
    TraceSaveCall("GsSubmitBlobDelete");
    if (!update || !IsSafeSaveComponentName(blob_name)) return E_INVALIDARG;
    XGameSaveUpdateObject::PendingOp op;
    op.is_delete = true;
    op.blob_name = blob_name;
    std::lock_guard<std::mutex> lock(update->mutex);
    update->ops.push_back(std::move(op));
    return S_OK;
}

HRESULT WINAPI GsSubmitUpdate(void* /*self*/, XGameSaveUpdateHandle update) {
    TraceSaveCall("GsSubmitUpdate");
    return ExecuteSubmitUpdate(update);
}

HRESULT WINAPI GsSubmitUpdateAsync(void* /*self*/,
                                   XGameSaveUpdateHandle update,
                                   XAsyncBlock* async) {
    TraceSaveCall("GsSubmitUpdateAsync");
    if (!update || !async) return E_INVALIDARG;
    update->ref_count.fetch_add(1, std::memory_order_relaxed);
    return TaskQueueEngine::Instance().CompleteWithFn(
        async, &GsSubmitUpdateAsync, "XGameSaveSubmitUpdateAsync",
        [update](std::vector<std::uint8_t>& /*out*/) -> HRESULT {
            const HRESULT hr = ExecuteSubmitUpdate(update);
            UpdateRelease(update);
            return hr;
        });
}

HRESULT WINAPI GsSubmitUpdateResult(void* /*self*/, XAsyncBlock* async) {
    TraceSaveCall("GsSubmitUpdateResult");
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &GsSubmitUpdateAsync, 0, nullptr, nullptr);
}

HRESULT WINAPI GsFilesGetFolderWithUiAsync(void* /*self*/,
                                           XUserHandle /*user*/,
                                           const char* /*scid*/,
                                           XAsyncBlock* async) {
    if (!async) return E_INVALIDARG;
    const auto path = GetSaveRootDirectory().string();
    return TaskQueueEngine::Instance().CompleteWithPayload(
        async, &GsFilesGetFolderWithUiAsync, "XGameSaveFilesGetFolderWithUiAsync",
        S_OK, path.c_str(), path.size() + 1);
}

HRESULT WINAPI GsFilesGetFolderWithUiResult(void* /*self*/,
                                            XAsyncBlock* async,
                                            std::size_t folder_size,
                                            char* folder_out) {
    if (!folder_out) return E_POINTER;
    std::size_t used = 0;
    return TaskQueueEngine::Instance().AsyncGetResult(
        async, &GsFilesGetFolderWithUiAsync, folder_size, folder_out, &used);
}

HRESULT WINAPI GsFilesGetRemainingQuota(void* /*self*/,
                                        XUserHandle /*user*/,
                                        const char* /*scid*/,
                                        std::int64_t* remaining_out) {
    if (!remaining_out) return E_POINTER;
    std::lock_guard<std::mutex> lock(g_save_io_mutex);
    const std::int64_t used = ComputeUsedBytesLocked(GetSaveRootDirectory());
    *remaining_out = (std::max)(std::int64_t{0}, kGameSaveQuotaBytes - used);
    return S_OK;
}

struct ComGameSaveObject {
    const void* const* vtable = nullptr;
    std::atomic<std::uint32_t> ref{1};
};

HRESULT WINAPI GsQi(ComGameSaveObject* self, REFIID /*riid*/, void** ppv) {
    if (!ppv) return E_POINTER;
    self->ref.fetch_add(1, std::memory_order_relaxed);
    *ppv = self;
    return S_OK;
}
ULONG WINAPI GsAddRef(ComGameSaveObject* self) {
    return self->ref.fetch_add(1, std::memory_order_relaxed) + 1;
}
ULONG WINAPI GsRelease(ComGameSaveObject* self) {
    const ULONG r = self->ref.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r == 0) delete self;
    return r;
}

const void* g_gamesave_vtable[64]{};

} // namespace

bool IsSafeSaveComponentName(const char* name) {
    if (!name || *name == '\0') return false;
    const std::size_t len = std::strlen(name);
    if (len > 128) return false;
    if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) return false;
    if (name[len - 1] == ' ' || name[len - 1] == '.') return false;
    for (std::size_t i = 0; i < len; ++i) {
        const unsigned char ch = static_cast<unsigned char>(name[i]);
        if (ch < 0x20u || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
            ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
            return false;
        }
    }
    const std::string s(name, len);
    if (s.find("..") != std::string::npos) return false;
    const std::size_t dot_pos = s.find('.');
    const std::string stem = (dot_pos == std::string::npos) ? s : s.substr(0, dot_pos);
    static constexpr const char* kReserved[] = {
        "CON", "PRN", "AUX", "NUL",
        "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
        "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
    };
    for (const char* r : kReserved) {
        if (EqualsIgnoreCaseAscii(stem, r)) return false;
    }
    return true;
}

void ShutdownGameSaveProvider() {
    std::lock_guard<std::mutex> lock(g_read_async_mutex);
    g_read_async_map.clear();
}

std::filesystem::path GetSaveRootDirectory() {
    wchar_t env_buf[MAX_PATH * 2]{};
    const DWORD env_len = GetEnvironmentVariableW(L"XSX_SAVE_ROOT", env_buf, static_cast<DWORD>(std::size(env_buf)));
    if (env_len > 0 && env_len < std::size(env_buf)) {
        return std::filesystem::path(std::wstring(env_buf, env_len)) / L"7952987A";
    }
    wchar_t mod_buf[MAX_PATH]{};
    HMODULE hm = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&GetSaveRootDirectory), &hm);
    const DWORD len = GetModuleFileNameW(hm, mod_buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        const auto bin_dir = std::filesystem::path(std::wstring(mod_buf, len)).parent_path();
        return bin_dir.parent_path().parent_path() / L"saves" / L"7952987A";
    }
    return std::filesystem::current_path() / L"saves" / L"7952987A";
}

void* CreateGameSaveProviderVtableObject(const void* const* fallback_base_vtable) {
    static bool built = false;
    static std::mutex m;
    {
        std::lock_guard<std::mutex> lock(m);
        if (!built) {
            for (std::size_t i = 0; i < 64; ++i) {
                g_gamesave_vtable[i] = fallback_base_vtable[i];
            }
            g_gamesave_vtable[0]  = reinterpret_cast<const void*>(&GsQi);
            g_gamesave_vtable[1]  = reinterpret_cast<const void*>(&GsAddRef);
            g_gamesave_vtable[2]  = reinterpret_cast<const void*>(&GsRelease);
            g_gamesave_vtable[3]  = reinterpret_cast<const void*>(&GsInitializeProvider);         // +0x18
            g_gamesave_vtable[4]  = reinterpret_cast<const void*>(&GsInitializeProviderAsync);    // +0x20
            g_gamesave_vtable[5]  = reinterpret_cast<const void*>(&GsInitializeProviderResult);   // +0x28
            g_gamesave_vtable[6]  = reinterpret_cast<const void*>(&GsCloseProvider);              // +0x30
            g_gamesave_vtable[7]  = reinterpret_cast<const void*>(&GsGetRemainingQuota);          // +0x38
            g_gamesave_vtable[8]  = reinterpret_cast<const void*>(&GsGetRemainingQuotaAsync);     // +0x40
            g_gamesave_vtable[9]  = reinterpret_cast<const void*>(&GsGetRemainingQuotaResult);    // +0x48
            g_gamesave_vtable[10] = reinterpret_cast<const void*>(&GsDeleteContainer);            // +0x50
            g_gamesave_vtable[11] = reinterpret_cast<const void*>(&GsDeleteContainerAsync);       // +0x58
            g_gamesave_vtable[12] = reinterpret_cast<const void*>(&GsDeleteContainerResult);      // +0x60
            g_gamesave_vtable[13] = reinterpret_cast<const void*>(&GsGetContainerInfo);           // +0x68
            g_gamesave_vtable[14] = reinterpret_cast<const void*>(&GsEnumerateContainerInfo);     // +0x70
            g_gamesave_vtable[15] = reinterpret_cast<const void*>(&GsEnumerateContainerInfoByName);// +0x78
            g_gamesave_vtable[16] = reinterpret_cast<const void*>(&GsCreateContainer);            // +0x80
            g_gamesave_vtable[17] = reinterpret_cast<const void*>(&GsCloseContainer);             // +0x88
            g_gamesave_vtable[18] = reinterpret_cast<const void*>(&GsEnumerateBlobInfo);          // +0x90
            g_gamesave_vtable[19] = reinterpret_cast<const void*>(&GsEnumerateBlobInfoByName);    // +0x98
            g_gamesave_vtable[20] = reinterpret_cast<const void*>(&GsReadBlobData);               // +0xA0
            g_gamesave_vtable[21] = reinterpret_cast<const void*>(&GsReadBlobDataAsync);          // +0xA8
            g_gamesave_vtable[22] = reinterpret_cast<const void*>(&GsReadBlobDataResult);         // +0xB0
            g_gamesave_vtable[23] = reinterpret_cast<const void*>(&GsCreateUpdate);               // +0xB8
            g_gamesave_vtable[24] = reinterpret_cast<const void*>(&GsCloseUpdate);                // +0xC0
            g_gamesave_vtable[25] = reinterpret_cast<const void*>(&GsSubmitBlobWrite);            // +0xC8
            g_gamesave_vtable[26] = reinterpret_cast<const void*>(&GsSubmitBlobDelete);           // +0xD0
            g_gamesave_vtable[27] = reinterpret_cast<const void*>(&GsSubmitUpdate);               // +0xD8
            g_gamesave_vtable[28] = reinterpret_cast<const void*>(&GsSubmitUpdateAsync);          // +0xE0
            g_gamesave_vtable[29] = reinterpret_cast<const void*>(&GsSubmitUpdateResult);         // +0xE8
            g_gamesave_vtable[30] = reinterpret_cast<const void*>(&GsFilesGetFolderWithUiAsync);  // +0xF0
            g_gamesave_vtable[31] = reinterpret_cast<const void*>(&GsFilesGetFolderWithUiResult); // +0xF8
            g_gamesave_vtable[32] = reinterpret_cast<const void*>(&GsFilesGetRemainingQuota);     // +0x100
            built = true;
        }
    }
    auto* obj = new ComGameSaveObject();
    obj->vtable = g_gamesave_vtable;
    return obj;
}

} // namespace xsx::xgr
