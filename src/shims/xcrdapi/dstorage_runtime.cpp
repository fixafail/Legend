#include "shims/xcrdapi/dstorage_runtime.h"
#include "shims/xcrdapi/decompression.h"
#include "common/api_abort.h"
#include "common/logger.h"
#include "common/vfs_sandbox.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <intrin.h>
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace xsx::ds {

namespace {

bool TraceStorage() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_STORAGE", nullptr, 0) != 0;
    return enabled;
}

// Record the producer once, while the enqueue call still has the guest stack.
// Worker failures occur later, after that stack has unwound.
void TracePhysicalReadBoundary(const DSTORAGE_REQUEST_X& req) {
    if (!TraceStorage() || !(req.options & kOptionDestIsPhysicalPages) ||
        !(req.options & kOptionZlibBit) || !req.page_offset ||
        ((req.page_offset + req.destination_size) & 0xFFFFu) != 0) return;
    static std::atomic_flag traced = ATOMIC_FLAG_INIT;
    if (traced.test_and_set(std::memory_order_relaxed)) return;
    void* stack[20]{};
    const WORD count = CaptureStackBackTrace(1, static_cast<DWORD>(std::size(stack)), stack, nullptr);
    const HMODULE title = GetModuleHandleW(nullptr);
    std::string message = "Physical compressed read ending on a page boundary, title stack";
    for (WORD i = 0; i < count; ++i) {
        HMODULE module = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(stack[i]), &module) && module == title) {
            char rva[32]{};
            std::snprintf(rva, sizeof(rva), " +0x%llX",
                static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(stack[i]) -
                                                reinterpret_cast<std::uintptr_t>(title)));
            message += rva;
        }
    }
    XSX_LOG_INFO("DStorage", message);
}

// Prueft, ob [ptr, ptr+size) vollstaendig committed und beschreibbar ist. Xbox-Ziele liegen
// teils in xmem-Placeholder-Aperturen; ein fehlgeschlagenes Mapping darf nicht zur AV im Worker fuehren.
bool IsWritableRange(void* ptr, std::uint64_t size) noexcept {
    constexpr DWORD kWritable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    auto cur = reinterpret_cast<std::uintptr_t>(ptr);
    const std::uintptr_t end = cur + static_cast<std::uintptr_t>(size);
    if (end < cur) return false;
    while (cur < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(cur), &mbi, sizeof(mbi)) == 0) return false;
        if (mbi.State != MEM_COMMIT || (mbi.Protect & kWritable) == 0u || (mbi.Protect & PAGE_GUARD) != 0u) {
            return false;
        }
        cur = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    }
    return true;
}

void WarnUnwritableDestination(const void* dst, std::uint64_t size, std::uint64_t options) noexcept {
    static std::atomic<std::uint32_t> warned{0};
    if (warned.fetch_add(1u, std::memory_order_relaxed) >= 16u) return;
    char msg[192]{};
    std::snprintf(msg, sizeof(msg), "ExecuteRequest: Ziel %p (size=0x%llX, options=0x%llX) nicht beschreibbar -> Request verworfen",
                  dst, static_cast<unsigned long long>(size), static_cast<unsigned long long>(options));
    XSX_LOG_WARN("XCRDAPI.dll", msg);
}

bool GuidEqual(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

using XMemWritePhysicalPagesFn = BOOL(WINAPI*)(const std::uintptr_t*, std::uint16_t, const void*, std::size_t);
using XMemNotifyUmaWriteFn = void(WINAPI*)(const void*, std::size_t);

XMemWritePhysicalPagesFn ResolveXMemWritePhysicalPages() noexcept {
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) {
        h_xmem = LoadLibraryW(L"xmem.dll");
    }
    return h_xmem ? reinterpret_cast<XMemWritePhysicalPagesFn>(
                        GetProcAddress(h_xmem, "XMemWritePhysicalPages"))
                  : nullptr;
}

XMemNotifyUmaWriteFn ResolveXMemNotifyUmaWrite() noexcept {
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    return h_xmem ? reinterpret_cast<XMemNotifyUmaWriteFn>(
                        GetProcAddress(h_xmem, "XMemNotifyUmaWrite"))
                  : nullptr;
}

struct ThreadLocalIoEvent {
    HANDLE handle = nullptr;
    ThreadLocalIoEvent() noexcept {
        handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    ~ThreadLocalIoEvent() {
        if (handle) {
            CloseHandle(handle);
            handle = nullptr;
        }
    }
};

// ---------------------------------------------------------------------------
// IDStorageFileX (43704F9F-27C6-4A9F-8815-D16527894DF4)
// ---------------------------------------------------------------------------
struct DStorageFileImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    SRWLOCK srw_lock = SRWLOCK_INIT;
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::uint64_t file_size = 0;
    std::wstring requested_path;
    std::string trace_name;

    static HRESULT WINAPI Qi(DStorageFileImpl* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, kIidIDStorageFileX)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    static ULONG WINAPI AddRef(DStorageFileImpl* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static ULONG WINAPI Release(DStorageFileImpl* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) {
            Close(self);
            delete self;
        }
        return r;
    }

    static void WINAPI Close(DStorageFileImpl* self) {
        if (!self) return;
        AcquireSRWLockExclusive(&self->srw_lock);
        if (self->handle != INVALID_HANDLE_VALUE) {
            CloseHandle(self->handle);
            self->handle = INVALID_HANDLE_VALUE;
        }
        ReleaseSRWLockExclusive(&self->srw_lock);
    }

    static HRESULT WINAPI GetFileInformation(DStorageFileImpl* self, BY_HANDLE_FILE_INFORMATION* info) {
        if (!self || !info) return E_INVALIDARG;
        AcquireSRWLockShared(&self->srw_lock);
        const HANDLE h = self->handle;
        const HRESULT hr = (h == INVALID_HANDLE_VALUE)
                               ? E_HANDLE
                               : (GetFileInformationByHandle(h, info) ? S_OK : HRESULT_FROM_WIN32(GetLastError()));
        ReleaseSRWLockShared(&self->srw_lock);
        return hr;
    }

    HRESULT ReadRangeDirect(std::uint64_t offset, std::uint32_t size, std::uint8_t* dst) {
        if (size == 0) return S_OK;
        if (!dst) return E_INVALIDARG;
        static thread_local ThreadLocalIoEvent tls_ev;
        AcquireSRWLockShared(&srw_lock);
        if (handle == INVALID_HANDLE_VALUE) {
            ReleaseSRWLockShared(&srw_lock);
            return E_HANDLE;
        }
        if (offset > file_size || static_cast<std::uint64_t>(size) > (file_size - offset)) {
            ReleaseSRWLockShared(&srw_lock);
            return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        }

        HRESULT hr = S_OK;
        std::size_t total_read = 0;
        while (total_read < size) {
            const std::uint64_t cur_off = offset + total_read;
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(cur_off & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(cur_off >> 32);
            if (tls_ev.handle) {
                ResetEvent(tls_ev.handle);
                ov.hEvent = reinterpret_cast<HANDLE>(reinterpret_cast<std::uintptr_t>(tls_ev.handle) | 1ULL);
            }
            const DWORD want = static_cast<DWORD>((std::min<std::size_t>)(size - total_read, 0x40000000u));
            DWORD got = 0;
            if (!ReadFile(handle, dst + total_read, want, &got, &ov)) {
                const DWORD err = GetLastError();
                if (err != ERROR_IO_PENDING) {
                    hr = HRESULT_FROM_WIN32(err);
                    break;
                }
                if (!GetOverlappedResult(handle, &ov, &got, TRUE)) {
                    hr = HRESULT_FROM_WIN32(GetLastError());
                    break;
                }
            }
            if (got == 0) {
                hr = HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
                break;
            }
            total_read += got;
        }
        ReleaseSRWLockShared(&srw_lock);
        return hr;
    }

    HRESULT ReadRange(std::uint64_t offset, std::uint32_t size, std::vector<std::uint8_t>& out) {
        out.resize(size);
        return (size == 0) ? S_OK : ReadRangeDirect(offset, size, out.data());
    }
};

const void* const kFileVtable[5] = {
    reinterpret_cast<const void*>(&DStorageFileImpl::Qi),
    reinterpret_cast<const void*>(&DStorageFileImpl::AddRef),
    reinterpret_cast<const void*>(&DStorageFileImpl::Release),
    reinterpret_cast<const void*>(&DStorageFileImpl::Close),
    reinterpret_cast<const void*>(&DStorageFileImpl::GetFileInformation),
};

// ---------------------------------------------------------------------------
// IDStorageStatusArrayX (CD66D752-2786-44F7-9070-E2A6FDAD3F1B)
// ---------------------------------------------------------------------------
struct DStorageStatusArrayImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    std::uint32_t capacity = 0;
    std::string name;

    struct Slot {
        std::uint32_t pending_count = 0;
        HRESULT hresult = S_OK;
    };
    std::mutex slot_mutex;
    std::vector<Slot> slots;

    explicit DStorageStatusArrayImpl(std::uint32_t cap, const char* nm)
        : vtable(nullptr), capacity(cap), name(nm ? nm : ""), slots(cap) {}

    void MarkQueued(std::uint32_t index) {
        std::lock_guard lock(slot_mutex);
        auto& slot = slots[index];
        if (!slot.pending_count) slot.hresult = S_OK;
        ++slot.pending_count;
    }

    void MarkCompleted(std::uint32_t index, HRESULT hr) {
        std::lock_guard lock(slot_mutex);
        auto& slot = slots[index];
        if (SUCCEEDED(slot.hresult)) slot.hresult = hr;
        if (slot.pending_count) --slot.pending_count;
    }

    static HRESULT WINAPI Qi(DStorageStatusArrayImpl* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, kIidIDStorageStatusArrayX)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    static ULONG WINAPI AddRef(DStorageStatusArrayImpl* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static ULONG WINAPI Release(DStorageStatusArrayImpl* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) delete self;
        return r;
    }

    static bool WINAPI IsComplete(DStorageStatusArrayImpl* self, std::uint32_t index) {
        if (!self || index >= self->capacity) return true;
        std::lock_guard lock(self->slot_mutex);
        return self->slots[index].pending_count == 0;
    }

    static HRESULT WINAPI GetHResult(DStorageStatusArrayImpl* self, std::uint32_t index) {
        if (!self || index >= self->capacity) return E_INVALIDARG;
        std::lock_guard lock(self->slot_mutex);
        const auto& slot = self->slots[index];
        return slot.pending_count ? E_PENDING : slot.hresult;
    }
};

const void* const kStatusArrayVtable[5] = {
    reinterpret_cast<const void*>(&DStorageStatusArrayImpl::Qi),
    reinterpret_cast<const void*>(&DStorageStatusArrayImpl::AddRef),
    reinterpret_cast<const void*>(&DStorageStatusArrayImpl::Release),
    reinterpret_cast<const void*>(&DStorageStatusArrayImpl::IsComplete),
    reinterpret_cast<const void*>(&DStorageStatusArrayImpl::GetHResult),
};

// ---------------------------------------------------------------------------
// IDStorageQueueX1 (3C02CB0C-C050-4195-99A1-A1CE94BA33C5)
// ---------------------------------------------------------------------------
struct QueueOp {
    enum class Kind : std::uint8_t {
        Request  = 0,
        Status   = 1,
        Signal   = 2,
        SetEvent = 3,
    };
    Kind kind = Kind::Request;
    DSTORAGE_REQUEST_X request{};
    DStorageFileImpl* pinned_file = nullptr;
    DStorageStatusArrayImpl* status_array = nullptr;
    std::uint32_t status_index = 0;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    std::uint64_t fence_value = 0;
    HANDLE event_handle = nullptr;
    bool canceled = false;
};

struct DStorageFactoryImpl;
void DetachQueueFromFactory(DStorageFactoryImpl* factory, struct DStorageQueueImpl* q);

struct DStorageQueueImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    DStorageFactoryImpl* owner_factory = nullptr;
    DSTORAGE_QUEUE_DESC_X desc{};
    bool auto_submit_disabled = false;
    std::uint64_t forced_submits = 0; // PKT-31 (C-07): full queues submitted without auto-submit (under mutex)
    std::string name_copy;

    HANDLE error_event = nullptr;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<QueueOp> staged;
    std::deque<QueueOp> submitted;
    // AUD-31 (A31-11): the operation the worker runs right now; the queue's capacity counts staged, submitted and
    // running operations, so a full queue holds the title back until the worker frees a place.
    std::size_t executing = 0;
    bool closed = false;
    bool worker_started = false;
    std::thread worker;

    HRESULT batch_error = S_OK;
    DSTORAGE_ERROR_RECORD_X error_record{};

    DStorageQueueImpl(DStorageFactoryImpl* factory, const DSTORAGE_QUEUE_DESC_X& d, bool manual_submit)
        : vtable(nullptr),
          owner_factory(factory),
          desc(d),
          auto_submit_disabled(manual_submit),
          name_copy(d.name ? d.name : "") {
        desc.name = name_copy.empty() ? nullptr : name_copy.c_str();
        if (desc.capacity == 0) {
            desc.capacity = 128;
        } else if (desc.capacity < 2u) {
            desc.capacity = 2;
        } else if (desc.capacity > 8192u) {
            desc.capacity = 8192u;
        }
        error_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }

    ~DStorageQueueImpl() {
        ShutdownWorker();
        if (owner_factory) {
            auto* f = owner_factory;
            owner_factory = nullptr;
            DetachQueueFromFactory(f, this);
        }
        if (error_event) {
            CloseHandle(error_event);
            error_event = nullptr;
        }
    }

    void EnsureWorkerLocked() {
        if (!worker_started && !closed) {
            worker_started = true;
            worker = std::thread([this]() { WorkerLoop(); });
        }
    }

    void ShutdownWorker() {
        std::thread to_join;
        std::deque<QueueOp> drop_staged;
        std::deque<QueueOp> drop_sub;
        {
            std::lock_guard<std::mutex> lock(mutex);
            closed = true;
            drop_staged.swap(staged);
            drop_sub.swap(submitted);
            if (worker_started && worker.joinable()) {
                to_join = std::move(worker);
            }
            worker_started = false;
        }
        cv.notify_all();
        if (to_join.joinable()) {
            to_join.join();
        }
        auto release_ops = [](std::deque<QueueOp>& q) {
            for (auto& op : q) {
                if (op.pinned_file) DStorageFileImpl::Release(op.pinned_file);
                if (op.status_array) {
                    op.status_array->MarkCompleted(op.status_index, E_ABORT);
                    DStorageStatusArrayImpl::Release(op.status_array);
                }
            }
        };
        release_ops(drop_staged);
        release_ops(drop_sub);
    }

    void RecordError(HRESULT hr, const QueueOp& op) {
        std::lock_guard<std::mutex> lock(mutex);
        if (SUCCEEDED(batch_error)) {
            batch_error = hr;
        }
        if (error_record.failure_count == 0) {
            auto& first = error_record.first_failure;
            first.hresult = hr;
            first.command_type = static_cast<UINT>(op.kind);
            if (op.kind == QueueOp::Kind::Signal) {
                first.signal = {op.fence.Get(), op.fence_value};
            } else {
                const auto& req = op.request;
                first.request.options = req.options;
                first.request.destination = req.destination;
                first.request.destination_size = req.destination_size;
                first.request.source_size = req.source_size;
                first.request.cancellation_tag = req.cancellation_tag;
                if (op.pinned_file) {
                    first.request.file_offset = req.file_offset;
                    wcsncpy_s(first.request.filename, op.pinned_file->requested_path.c_str(), _TRUNCATE);
                } else {
                    first.request.source = req.source;
                }
                if (req.name) strncpy_s(first.request.name, req.name, _TRUNCATE);
            }
        }
        ++error_record.failure_count;
        if (error_event) {
            SetEvent(error_event);
        }
    }

    HRESULT ExecuteRequest(const DSTORAGE_REQUEST_X& req) {
        if (req.destination_size == 0) {
            return S_OK;
        }
        const bool dest_phys = (req.options & kOptionDestIsPhysicalPages) != 0;
        const bool src_mem = (req.options & kOptionSourceIsMemory) != 0 ||
                             desc.source_type == static_cast<std::uint64_t>(DStorageRequestSourceType::Memory);

        if (!req.destination || !req.source) {
            return E_INVALIDARG;
        }

        if (!dest_phys && !IsWritableRange(req.destination, req.destination_size)) {
            WarnUnwritableDestination(req.destination, req.destination_size, req.options);
            return HRESULT_FROM_WIN32(ERROR_INVALID_ADDRESS);
        }

        const bool uncompressed_direct = !dest_phys && ((req.options & kOptionProcessingMask) == 0u);
        if (!src_mem && uncompressed_direct && req.source_size == req.destination_size) {
            auto* file = reinterpret_cast<DStorageFileImpl*>(req.source);
            const HRESULT rhr = file->ReadRangeDirect(req.file_offset, req.destination_size,
                                                      static_cast<std::uint8_t*>(req.destination));
            if (SUCCEEDED(rhr)) {
                if (auto notify_fn = ResolveXMemNotifyUmaWrite()) {
                    notify_fn(req.destination, req.destination_size);
                }
            }
            return rhr;
        }

        std::vector<std::uint8_t> src_storage;
        const std::uint8_t* src_ptr = nullptr;
        if (src_mem) {
            src_ptr = static_cast<const std::uint8_t*>(req.source);
        } else {
            auto* file = reinterpret_cast<DStorageFileImpl*>(req.source);
            const HRESULT rhr = file->ReadRange(req.file_offset, req.source_size, src_storage);
            if (FAILED(rhr)) {
                return rhr;
            }
            src_ptr = src_storage.data();
        }

        if (uncompressed_direct) {
            const HRESULT uhr = DecompressRequestPayload(req.options, src_ptr, req.source_size,
                                                         static_cast<std::uint8_t*>(req.destination),
                                                         req.destination_size);
            if (SUCCEEDED(uhr)) {
                if (auto notify_fn = ResolveXMemNotifyUmaWrite()) {
                    notify_fn(req.destination, req.destination_size);
                }
            }
            return uhr;
        }

        std::vector<std::uint8_t> decoded;
        std::uint8_t* target_buf = static_cast<std::uint8_t*>(req.destination);
        if (dest_phys) {
            decoded.resize(req.destination_size);
            target_buf = decoded.data();
        }

        const HRESULT dhr = DecompressRequestPayload(req.options, src_ptr, req.source_size,
                                                     target_buf, req.destination_size, req.intermediate_size);
        if (FAILED(dhr)) {
            return dhr;
        }

        if (dest_phys) {
            auto write_fn = ResolveXMemWritePhysicalPages();
            if (!write_fn) {
                return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
            }
            const auto* pages = reinterpret_cast<const std::uintptr_t*>(req.destination);
            if (!write_fn(pages, req.page_offset, decoded.data(), decoded.size())) {
                return E_INVALIDARG;
            }
        } else {
            if (auto notify_fn = ResolveXMemNotifyUmaWrite()) {
                notify_fn(req.destination, req.destination_size);
            }
        }
        return S_OK;
    }

    void WorkerLoop() {
        std::uint64_t requests = 0;
        std::uint64_t transferred = 0;
        std::uint64_t batch = 0;
        const bool trace_batches = GetEnvironmentVariableW(L"XSX_TRACE_STORAGE_RANGES", nullptr, 0) != 0;
        bool finished_one = false;
        while (true) {
            QueueOp op;
            {
                std::unique_lock<std::mutex> lock(mutex);
                if (finished_one) {
                    if (executing > 0) --executing;
                    cv.notify_all(); // a title thread may wait for a place in the queue
                }
                cv.wait(lock, [this]() { return closed || !submitted.empty(); });
                if (closed && submitted.empty()) {
                    return;
                }
                op = std::move(submitted.front());
                submitted.pop_front();
                ++executing;
                finished_one = true;
            }

            if (op.kind == QueueOp::Kind::Request) {
                if (!op.canceled) {
                    const HRESULT hr = ExecuteRequest(op.request);
                    if (op.pinned_file && !op.pinned_file->trace_name.empty()) {
                        char range[260]{};
                        std::snprintf(range, sizeof(range),
                            " off=%llu src=%u dst=%p len=%u pageoff=%u opt=%llX hr=%08lX queue=%p batch=%llu",
                            op.request.file_offset, op.request.source_size, op.request.destination,
                            op.request.destination_size, op.request.page_offset, op.request.options,
                            static_cast<unsigned long>(hr), static_cast<void*>(this), batch);
                        XSX_LOG_INFO("DS_RANGE", op.pinned_file->trace_name + range);
                    }
                    if (TraceStorage()) {
                        ++requests;
                        if (SUCCEEDED(hr)) transferred += op.request.destination_size;
                        if (requests <= 4 || (requests & (requests - 1)) == 0 || FAILED(hr)) {
                            char msg[224]{};
                            std::snprintf(msg, sizeof(msg),
                                "queue=%s request=%llu completed_bytes=%llu options=0x%llX src=%u dst=%u hr=0x%08lX",
                                name_copy.c_str(), requests, transferred, op.request.options, op.request.source_size,
                                op.request.destination_size, static_cast<unsigned long>(hr));
                            XSX_LOG_INFO("DStorage", msg);
                        }
                    }
                    if (FAILED(hr)) {
                        static std::atomic<std::uint32_t> failed_logs{0};
                        if (failed_logs.fetch_add(1u, std::memory_order_relaxed) < 16u) {
                            char msg[200]{};
                            std::snprintf(msg, sizeof(msg),
                                          "ExecuteRequest failed hr=0x%08lX options=0x%llX src_size=0x%X dst_size=0x%X",
                                          static_cast<unsigned long>(hr),
                                          static_cast<unsigned long long>(op.request.options),
                                          static_cast<unsigned>(op.request.source_size),
                                          static_cast<unsigned>(op.request.destination_size));
                            XSX_LOG_WARN("XCRDAPI.dll", msg);
                            if (TraceStorage() && op.pinned_file) {
                                wchar_t path[2048]{};
                                const DWORD n = GetFinalPathNameByHandleW(op.pinned_file->handle, path,
                                    static_cast<DWORD>(std::size(path)), FILE_NAME_NORMALIZED);
                                if (n && n < std::size(path)) {
                                    char detail[260]{};
                                    std::snprintf(detail, sizeof(detail), " offset=%llu page_offset=%u reserved12=%u reserved14=%u reserved1c=%u intermediate=%u",
                                        op.request.file_offset, op.request.page_offset, op.request.reserved0, op.request.reserved1,
                                        op.request.reserved2, op.request.intermediate_size);
                                    XSX_LOG_INFO("DStorage", "Failed file range " + std::filesystem::path(path).filename().string() + detail);
                                }
                            }
                        }
                        RecordError(hr, op);
                    }
                }
                if (op.pinned_file) {
                    DStorageFileImpl::Release(op.pinned_file);
                }
            } else if (op.kind == QueueOp::Kind::Status) {
                HRESULT status_hr = S_OK;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    status_hr = batch_error;
                    batch_error = S_OK;
                }
                if (op.status_array) {
                    if (trace_batches) {
                        char message[160]{};
                        std::snprintf(message, sizeof(message), "queue=%p batch=%llu array=%p slot=%u hr=%08lX",
                            static_cast<void*>(this), batch, static_cast<void*>(op.status_array), op.status_index,
                            static_cast<unsigned long>(status_hr));
                        XSX_LOG_INFO("DS_STATUS", message);
                        ++batch;
                    }
                    op.status_array->MarkCompleted(op.status_index, status_hr);
                    DStorageStatusArrayImpl::Release(op.status_array);
                }
            } else if (op.kind == QueueOp::Kind::Signal) {
                // PKT-31 (C-07): a fence signal does not end a status batch; the next EnqueueStatus still reports the
                // failures of every request since the previous one (before, a Signal in between cleared them).
                if (op.fence) {
                    const HRESULT hr = op.fence->Signal(op.fence_value);
                    if (FAILED(hr)) RecordError(hr, op);
                }
            } else if (op.kind == QueueOp::Kind::SetEvent) {
                if (op.event_handle) {
                    SetEvent(op.event_handle);
                }
            }
        }
    }

    void SubmitLocked() {
        if (staged.empty()) return;
        EnsureWorkerLocked();
        while (!staged.empty()) {
            submitted.push_back(std::move(staged.front()));
            staged.pop_front();
        }
        cv.notify_all();
    }

    void EnqueueOp(QueueOp&& op) {
        std::unique_lock lock(mutex);
        // PKT-31 (C-07): a full queue with auto-submit disabled submits what it holds instead of waiting: only the
        // calling thread could submit, so the wait never ended. The requests keep their order; only their submission
        // comes earlier than the title's own Submit.
        const auto outstanding = [this] { return staged.size() + submitted.size() + executing; };
        if (auto_submit_disabled && !closed && !staged.empty() && outstanding() >= static_cast<std::size_t>(desc.capacity - 1u)) {
            ++forced_submits;
            if (forced_submits <= 8u || (forced_submits % 1024u) == 0u) {
                char line[160]{};
                std::snprintf(line, sizeof(line), "Queue %p full with auto-submit disabled: %zu staged requests submitted (#%llu)",
                              static_cast<void*>(this), staged.size(), static_cast<unsigned long long>(forced_submits));
                XSX_LOG_WARN("DStorage", line);
            }
            SubmitLocked();
        }
        cv.wait(lock, [&] { return closed || outstanding() < static_cast<std::size_t>(desc.capacity - 1u); });
        if (closed) {
            if (op.pinned_file) DStorageFileImpl::Release(op.pinned_file);
            if (op.status_array) {
                op.status_array->MarkCompleted(op.status_index, E_ABORT);
                DStorageStatusArrayImpl::Release(op.status_array);
            }
            return;
        }
        staged.push_back(std::move(op));
        if (!auto_submit_disabled && staged.size() >= desc.capacity / 2u) SubmitLocked();
    }

    static HRESULT WINAPI Qi(DStorageQueueImpl* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        // The table below implements IDStorageQueueX2 and with it X1 and X.
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, kIidIDStorageQueueX) ||
            GuidEqual(riid, kIidIDStorageQueueX1) || GuidEqual(riid, kIidIDStorageQueueX2)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    static ULONG WINAPI AddRef(DStorageQueueImpl* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static ULONG WINAPI Release(DStorageQueueImpl* self) {
        const ULONG r = self->ref_count.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r == 0) {
            delete self;
        }
        return r;
    }

    static void WINAPI EnqueueRequest(DStorageQueueImpl* self, const DSTORAGE_REQUEST_X* req) {
        if (!self || !req) return;
        TracePhysicalReadBoundary(*req);
        QueueOp op;
        op.kind = QueueOp::Kind::Request;
        op.request = *req;
        const bool src_mem = (req->options & kOptionSourceIsMemory) != 0 ||
                             self->desc.source_type == static_cast<std::uint64_t>(DStorageRequestSourceType::Memory);
        if (!src_mem && req->source) {
            op.pinned_file = reinterpret_cast<DStorageFileImpl*>(req->source);
            DStorageFileImpl::AddRef(op.pinned_file);
        }
        self->EnqueueOp(std::move(op));
    }

    static void WINAPI EnqueueStatus(DStorageQueueImpl* self, DStorageStatusArrayImpl* sa, std::uint32_t idx) {
        if (!self || !sa || idx >= sa->capacity) return;
        QueueOp op;
        op.kind = QueueOp::Kind::Status;
        op.status_array = sa;
        op.status_index = idx;
        DStorageStatusArrayImpl::AddRef(sa);
        sa->MarkQueued(idx);
        self->EnqueueOp(std::move(op));
    }

    static void WINAPI EnqueueSignal(DStorageQueueImpl* self, void* fence, std::uint64_t val) {
        if (!self || !fence) return;
        QueueOp op;
        op.kind = QueueOp::Kind::Signal;
        op.fence = static_cast<ID3D12Fence*>(fence);
        op.fence_value = val;
        self->EnqueueOp(std::move(op));
    }

    static void WINAPI Submit(DStorageQueueImpl* self) {
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (!self->closed) self->SubmitLocked();
    }

    static void WINAPI CancelRequestsWithTag(DStorageQueueImpl* self, std::uint64_t mask, std::uint64_t value) {
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        for (auto& op : self->staged) {
            if (op.kind == QueueOp::Kind::Request && (op.request.cancellation_tag & mask) == value) {
                op.canceled = true;
            }
        }
        for (auto& op : self->submitted) {
            if (op.kind == QueueOp::Kind::Request && (op.request.cancellation_tag & mask) == value) {
                op.canceled = true;
            }
        }
    }

    static void WINAPI Close(DStorageQueueImpl* self) {
        if (!self) return;
        self->ShutdownWorker();
        if (self->owner_factory) {
            auto* f = self->owner_factory;
            self->owner_factory = nullptr;
            DetachQueueFromFactory(f, self);
        }
    }

    static HANDLE WINAPI GetErrorEvent(DStorageQueueImpl* self) {
        return self ? self->error_event : nullptr;
    }

    static void WINAPI RetrieveErrorRecord(DStorageQueueImpl* self, DSTORAGE_ERROR_RECORD_X* rec_out) {
        if (!self || !rec_out) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        *rec_out = self->error_record;
        self->error_record = DSTORAGE_ERROR_RECORD_X{};
    }

    static void WINAPI Query(DStorageQueueImpl* self, DSTORAGE_QUEUE_INFO_X* info_out) {
        if (!self || !info_out) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        info_out->desc = self->desc;
        const auto staged_count = static_cast<std::uint16_t>(self->staged.size());
        // AUD-31 (A31-11): the empty slots are those no staged, submitted or running operation holds.
        const std::size_t outstanding = self->staged.size() + self->submitted.size() + self->executing;
        const std::size_t usable = static_cast<std::size_t>(self->desc.capacity - 1u);
        info_out->empty_slot_count = static_cast<std::uint16_t>(outstanding < usable ? usable - outstanding : 0u);
        info_out->request_count_until_auto_submit = self->auto_submit_disabled ? 0u :
            static_cast<std::uint16_t>(self->desc.capacity / 2u - staged_count);
        info_out->reserved = 0;
    }

    // IDStorageQueueX2 slot 13: the extended queue information is not provided yet.
    static void WINAPI Query1(DStorageQueueImpl*, void*) {
        xsx::AbortUnimplementedApi("IDStorageQueueX2", 13, "Query1", _ReturnAddress());
    }
    static void WINAPI EnqueueSetEvent(DStorageQueueImpl* self, HANDLE h) {
        if (!self || !h) return;
        QueueOp op;
        op.kind = QueueOp::Kind::SetEvent;
        op.event_handle = h;
        self->EnqueueOp(std::move(op));
    }
};

const void* const kQueueVtable[14] = {
    reinterpret_cast<const void*>(&DStorageQueueImpl::Qi),
    reinterpret_cast<const void*>(&DStorageQueueImpl::AddRef),
    reinterpret_cast<const void*>(&DStorageQueueImpl::Release),
    reinterpret_cast<const void*>(&DStorageQueueImpl::EnqueueRequest),
    reinterpret_cast<const void*>(&DStorageQueueImpl::EnqueueStatus),
    reinterpret_cast<const void*>(&DStorageQueueImpl::EnqueueSignal),
    reinterpret_cast<const void*>(&DStorageQueueImpl::Submit),
    reinterpret_cast<const void*>(&DStorageQueueImpl::CancelRequestsWithTag),
    reinterpret_cast<const void*>(&DStorageQueueImpl::Close),
    reinterpret_cast<const void*>(&DStorageQueueImpl::GetErrorEvent),
    reinterpret_cast<const void*>(&DStorageQueueImpl::RetrieveErrorRecord),
    reinterpret_cast<const void*>(&DStorageQueueImpl::Query),
    reinterpret_cast<const void*>(&DStorageQueueImpl::EnqueueSetEvent),
    reinterpret_cast<const void*>(&DStorageQueueImpl::Query1),
};

// ---------------------------------------------------------------------------
// IDStorageFactoryX2 (62959D11-D45F-4884-A0A3-F7862EA243AE) and its bases X1 and X
// ---------------------------------------------------------------------------
struct DStorageFactoryImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    std::mutex mutex;
    std::uint32_t staging_buffer_size = 0x2000000u;
    std::uint32_t debug_flags = 0;
    std::uint64_t cpu_affinity = 0;
    std::vector<DStorageQueueImpl*> live_queues;

    static HRESULT WINAPI Qi(DStorageFactoryImpl* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        // The table below implements IDStorageFactoryX2 and with it X1 and X.
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, kIidIDStorageFactoryX) ||
            GuidEqual(riid, kIidIDStorageFactoryX1) || GuidEqual(riid, kIidIDStorageFactoryX2)) {
            self->ref_count.fetch_add(1, std::memory_order_relaxed);
            *ppv = self;
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    static ULONG WINAPI AddRef(DStorageFactoryImpl* self) {
        return self->ref_count.fetch_add(1, std::memory_order_relaxed) + 1;
    }

    static ULONG WINAPI Release(DStorageFactoryImpl* self) {
        // Singleton: bleibt waehrend der Prozesslebensdauer gueltig bis Shutdown
        return self->ref_count.load(std::memory_order_relaxed);
    }

    static HRESULT WINAPI CreateQueue1(DStorageFactoryImpl* self,
                                       const DSTORAGE_QUEUE_DESC1_X* desc,
                                       REFIID riid,
                                       void** ppv) {
        if (!self || !desc || !ppv) return E_INVALIDARG;
        *ppv = nullptr;
        auto* q = new DStorageQueueImpl(self, desc->base, (desc->options & 1u) != 0);
        if (TraceStorage()) {
            XSX_LOG_INFO("DStorage", "Opening queue " + q->name_copy + " source=" + std::to_string(q->desc.source_type));
        }
        q->vtable = kQueueVtable;
        if (FAILED(DStorageQueueImpl::Qi(q, riid, ppv))) {
            delete q;
            return E_NOINTERFACE;
        }
        {
            std::lock_guard<std::mutex> lock(self->mutex);
            self->live_queues.push_back(q);
        }
        // Wir halten genau 1 Caller-Ref (von Qi) plus Ownership-Eintrag bis Close(); Start-Ref=1 freigeben
        DStorageQueueImpl::Release(q);
        return S_OK;
    }

    static HRESULT WINAPI CreateQueue(DStorageFactoryImpl* self,
                                      const DSTORAGE_QUEUE_DESC_X* desc,
                                      REFIID riid,
                                      void** ppv) {
        if (!desc) return E_INVALIDARG;
        const DSTORAGE_QUEUE_DESC1_X extended{*desc, 0};
        return CreateQueue1(self, &extended, riid, ppv);
    }

    static HRESULT WINAPI OpenFile(DStorageFactoryImpl* /*self*/,
                                   const wchar_t* path,
                                   REFIID riid,
                                   void** ppv) {
        if (!path || !*path || !ppv) return E_INVALIDARG;
        *ppv = nullptr;
        const std::wstring mapped = xsx::vfs::ResolveVfsPath(path, false);
        HANDLE h = CreateFileW(mapped.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        LARGE_INTEGER fsize{};
        if (!GetFileSizeEx(h, &fsize)) {
            const DWORD err = GetLastError();
            CloseHandle(h);
            return HRESULT_FROM_WIN32(err);
        }
        auto* f = new DStorageFileImpl();
        f->requested_path = path;
        f->vtable = kFileVtable;
        f->handle = h;
        f->file_size = static_cast<std::uint64_t>(fsize.QuadPart);
        if (GetEnvironmentVariableW(L"XSX_TRACE_STORAGE_RANGES", nullptr, 0)) {
            const auto name = std::filesystem::path(mapped).filename().u8string();
            f->trace_name.assign(name.begin(), name.end());
        }
        const HRESULT hr = DStorageFileImpl::Qi(f, riid, ppv);
        DStorageFileImpl::Release(f);
        return hr;
    }

    static HRESULT WINAPI CreateStatusArray(DStorageFactoryImpl* /*self*/,
                                            std::uint32_t capacity,
                                            const char* name,
                                            REFIID riid,
                                            void** ppv) {
        if (capacity == 0 || !ppv) return E_INVALIDARG;
        *ppv = nullptr;
        auto* sa = new DStorageStatusArrayImpl(capacity, name);
        sa->vtable = kStatusArrayVtable;
        const HRESULT hr = DStorageStatusArrayImpl::Qi(sa, riid, ppv);
        DStorageStatusArrayImpl::Release(sa);
        return hr;
    }

    static void WINAPI SetDebugFlags(DStorageFactoryImpl* self, std::uint32_t flags) {
        if (self) self->debug_flags = flags;
    }

    static HRESULT WINAPI SetCpuAffinity(DStorageFactoryImpl* self, std::uint64_t affinity) {
        if (!self) return E_INVALIDARG;
        self->cpu_affinity = affinity;
        return S_OK;
    }

    static HRESULT WINAPI SetStagingBufferSize(DStorageFactoryImpl* self, std::uint32_t size) {
        if (!self || size == 0) return E_INVALIDARG;
        self->staging_buffer_size = size;
        XSX_LOG_INFO("XCRDAPI.dll", "IDStorageFactoryX::SetStagingBufferSize bytes=" + std::to_string(size));
        return S_OK;
    }

    // IDStorageFactoryX1 slot 9: the statistics are not collected yet.
    static void WINAPI GetStats(DStorageFactoryImpl*, void*) {
        xsx::AbortUnimplementedApi("IDStorageFactoryX1", 9, "GetStats", _ReturnAddress());
    }
};

const void* const kFactoryVtable[11] = {
    reinterpret_cast<const void*>(&DStorageFactoryImpl::Qi),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::AddRef),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::Release),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::CreateQueue),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::OpenFile),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::CreateStatusArray),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetCpuAffinity),       // 6
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetDebugFlags),        // 7
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetStagingBufferSize), // 8
    reinterpret_cast<const void*>(&DStorageFactoryImpl::GetStats),             // 9 (X1)
    reinterpret_cast<const void*>(&DStorageFactoryImpl::CreateQueue1),
};

void DetachQueueFromFactory(DStorageFactoryImpl* factory, DStorageQueueImpl* q) {
    if (!factory || !q) return;
    std::lock_guard<std::mutex> lock(factory->mutex);
    auto it = std::find(factory->live_queues.begin(), factory->live_queues.end(), q);
    if (it != factory->live_queues.end()) {
        factory->live_queues.erase(it);
    }
}

std::mutex g_factory_mutex;
DStorageFactoryImpl* g_factory = nullptr;

} // namespace

HRESULT GetFactorySingleton(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    *ppv = nullptr;
    std::lock_guard<std::mutex> lock(g_factory_mutex);
    if (!g_factory) {
        g_factory = new DStorageFactoryImpl();
        g_factory->vtable = kFactoryVtable;
    }
    return DStorageFactoryImpl::Qi(g_factory, riid, ppv);
}

void ShutdownDirectStorageRuntime() {
    DStorageFactoryImpl* f = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_factory_mutex);
        f = g_factory;
        g_factory = nullptr;
    }
    if (!f) return;
    std::vector<DStorageQueueImpl*> queues;
    {
        std::lock_guard<std::mutex> lock(f->mutex);
        queues.swap(f->live_queues);
    }
    for (DStorageQueueImpl* q : queues) {
        if (q) {
            q->owner_factory = nullptr;
            q->ShutdownWorker();
        }
    }
    delete f;
}

} // namespace xsx::ds
