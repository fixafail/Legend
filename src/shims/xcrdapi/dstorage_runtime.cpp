#include "shims/xcrdapi/dstorage_runtime.h"
#include "shims/xcrdapi/decompression.h"
#include "common/logger.h"
#include "common/vfs_sandbox.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace xsx::ds {

namespace {

bool GuidEqual(const GUID& a, const GUID& b) noexcept {
    return std::memcmp(&a, &b, sizeof(GUID)) == 0;
}

using XMemWritePhysicalPagesFn = BOOL(WINAPI*)(const std::uintptr_t*, std::uint16_t, const void*, std::size_t);

XMemWritePhysicalPagesFn ResolveXMemWritePhysicalPages() noexcept {
    HMODULE h_xmem = GetModuleHandleW(L"xmem.dll");
    if (!h_xmem) {
        h_xmem = LoadLibraryW(L"xmem.dll");
    }
    return h_xmem ? reinterpret_cast<XMemWritePhysicalPagesFn>(
                        GetProcAddress(h_xmem, "XMemWritePhysicalPages"))
                  : nullptr;
}

// ---------------------------------------------------------------------------
// IDStorageFileX (43704F9F-27C6-4A9F-8815-D16527894DF4)
// ---------------------------------------------------------------------------
struct DStorageFileImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    std::mutex mutex;
    HANDLE handle = INVALID_HANDLE_VALUE;
    std::uint64_t file_size = 0;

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
        std::lock_guard<std::mutex> lock(self->mutex);
        if (self->handle != INVALID_HANDLE_VALUE) {
            CloseHandle(self->handle);
            self->handle = INVALID_HANDLE_VALUE;
        }
    }

    static HRESULT WINAPI GetFileInformation(DStorageFileImpl* self, BY_HANDLE_FILE_INFORMATION* info) {
        if (!self || !info) return E_INVALIDARG;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (self->handle == INVALID_HANDLE_VALUE) return E_HANDLE;
        return GetFileInformationByHandle(self->handle, info)
                   ? S_OK
                   : HRESULT_FROM_WIN32(GetLastError());
    }

    HRESULT ReadRange(std::uint64_t offset, std::uint32_t size, std::vector<std::uint8_t>& out) {
        out.resize(size);
        if (size == 0) return S_OK;
        std::lock_guard<std::mutex> lock(mutex);
        if (handle == INVALID_HANDLE_VALUE) return E_HANDLE;
        if (offset > file_size || static_cast<std::uint64_t>(size) > (file_size - offset)) {
            return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
        }

        std::size_t total_read = 0;
        while (total_read < size) {
            const std::uint64_t cur_off = offset + total_read;
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(cur_off & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(cur_off >> 32);
            const DWORD want = static_cast<DWORD>((std::min<std::size_t>)(size - total_read, 0x40000000u));
            DWORD got = 0;
            if (!ReadFile(handle, out.data() + total_read, want, &got, &ov)) {
                return HRESULT_FROM_WIN32(GetLastError());
            }
            if (got == 0) {
                return HRESULT_FROM_WIN32(ERROR_HANDLE_EOF);
            }
            total_read += got;
        }
        return S_OK;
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
        std::atomic<std::uint32_t> pending_count{0};
        std::atomic<HRESULT> hresult{S_OK};
    };
    std::vector<Slot> slots;

    explicit DStorageStatusArrayImpl(std::uint32_t cap, const char* nm)
        : vtable(nullptr), capacity(cap), name(nm ? nm : ""), slots(cap) {}

    void MarkQueued(std::uint32_t index) {
        if (index < capacity) {
            slots[index].hresult.store(E_PENDING, std::memory_order_release);
            slots[index].pending_count.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void MarkCompleted(std::uint32_t index, HRESULT hr) {
        if (index < capacity) {
            const HRESULT prev = slots[index].hresult.load(std::memory_order_acquire);
            if (prev == E_PENDING || SUCCEEDED(prev)) {
                slots[index].hresult.store(hr, std::memory_order_release);
            }
            std::uint32_t cur = slots[index].pending_count.load(std::memory_order_acquire);
            while (cur > 0 && !slots[index].pending_count.compare_exchange_weak(
                                  cur, cur - 1, std::memory_order_acq_rel)) {
            }
        }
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
        return self->slots[index].pending_count.load(std::memory_order_acquire) == 0;
    }

    static HRESULT WINAPI GetHResult(DStorageStatusArrayImpl* self, std::uint32_t index) {
        if (!self || index >= self->capacity) return E_INVALIDARG;
        if (self->slots[index].pending_count.load(std::memory_order_acquire) != 0) {
            return E_PENDING;
        }
        return self->slots[index].hresult.load(std::memory_order_acquire);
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
    void* fence = nullptr;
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
    DSTORAGE_QUEUE_DESC1_X desc{};
    std::string name_copy;

    HANDLE error_event = nullptr;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<QueueOp> staged;
    std::deque<QueueOp> submitted;
    bool closed = false;
    bool worker_started = false;
    std::thread worker;

    HRESULT batch_error = S_OK;
    DSTORAGE_ERROR_RECORD_X error_record{};

    explicit DStorageQueueImpl(DStorageFactoryImpl* factory, const DSTORAGE_QUEUE_DESC1_X& d)
        : vtable(nullptr),
          owner_factory(factory),
          desc(d),
          name_copy(d.name ? d.name : "") {
        desc.name = name_copy.empty() ? nullptr : name_copy.c_str();
        if (desc.capacity == 0) {
            desc.capacity = 128;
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

    void RecordError(HRESULT hr, std::uint32_t cmd_type, const DSTORAGE_REQUEST_X& req) {
        std::lock_guard<std::mutex> lock(mutex);
        if (SUCCEEDED(batch_error)) {
            batch_error = hr;
        }
        if (error_record.failure_count == 0) {
            error_record.first_failure.hresult = hr;
            error_record.first_failure.command_type = cmd_type;
            error_record.first_failure.request = req;
            error_record.first_failure.request.name = nullptr; // avoid dangling caller pointer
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

        const bool uncompressed_direct = !dest_phys && ((req.options & kOptionCompressionMask) == 0u);
        if (uncompressed_direct) {
            return DecompressRequestPayload(req.options, src_ptr, req.source_size,
                                            static_cast<std::uint8_t*>(req.destination),
                                            req.destination_size);
        }

        std::vector<std::uint8_t> decoded;
        std::uint8_t* target_buf = static_cast<std::uint8_t*>(req.destination);
        if (dest_phys) {
            decoded.resize(req.destination_size);
            target_buf = decoded.data();
        }

        const HRESULT dhr = DecompressRequestPayload(req.options, src_ptr, req.source_size,
                                                     target_buf, req.destination_size);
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
        }
        return S_OK;
    }

    void WorkerLoop() {
        while (true) {
            QueueOp op;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this]() { return closed || !submitted.empty(); });
                if (closed && submitted.empty()) {
                    return;
                }
                op = submitted.front();
                submitted.pop_front();
            }

            if (op.kind == QueueOp::Kind::Request) {
                if (!op.canceled) {
                    const HRESULT hr = ExecuteRequest(op.request);
                    if (FAILED(hr)) {
                        RecordError(hr, 0, op.request);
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
                    op.status_array->MarkCompleted(op.status_index, status_hr);
                    DStorageStatusArrayImpl::Release(op.status_array);
                }
            } else if (op.kind == QueueOp::Kind::Signal) {
                if (op.fence) {
                    void** vt = *reinterpret_cast<void***>(op.fence);
                    using FenceSignalFn = HRESULT(WINAPI*)(void*, std::uint64_t);
                    auto fn = reinterpret_cast<FenceSignalFn>(vt[9]); // ID3D12Fence::Signal (+0x48)
                    if (fn) {
                        fn(op.fence, op.fence_value);
                    }
                }
            } else if (op.kind == QueueOp::Kind::SetEvent) {
                if (op.event_handle) {
                    SetEvent(op.event_handle);
                }
            }
        }
    }

    void EnqueueOpLocked(QueueOp&& op) {
        if (closed) {
            if (op.pinned_file) DStorageFileImpl::Release(op.pinned_file);
            if (op.status_array) {
                op.status_array->MarkCompleted(op.status_index, E_ABORT);
                DStorageStatusArrayImpl::Release(op.status_array);
            }
            return;
        }
        staged.push_back(std::move(op));
        if (staged.size() >= desc.capacity) {
            EnsureWorkerLocked();
            while (!staged.empty()) {
                submitted.push_back(std::move(staged.front()));
                staged.pop_front();
            }
            cv.notify_all();
        }
    }

    static HRESULT WINAPI Qi(DStorageQueueImpl* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, kIidIDStorageQueueX1)) {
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
        QueueOp op;
        op.kind = QueueOp::Kind::Request;
        op.request = *req;
        const bool src_mem = (req->options & kOptionSourceIsMemory) != 0 ||
                             self->desc.source_type == static_cast<std::uint64_t>(DStorageRequestSourceType::Memory);
        if (!src_mem && req->source) {
            op.pinned_file = reinterpret_cast<DStorageFileImpl*>(req->source);
            DStorageFileImpl::AddRef(op.pinned_file);
        }
        std::lock_guard<std::mutex> lock(self->mutex);
        self->EnqueueOpLocked(std::move(op));
    }

    static void WINAPI EnqueueStatus(DStorageQueueImpl* self, DStorageStatusArrayImpl* sa, std::uint32_t idx) {
        if (!self || !sa || idx >= sa->capacity) return;
        QueueOp op;
        op.kind = QueueOp::Kind::Status;
        op.status_array = sa;
        op.status_index = idx;
        DStorageStatusArrayImpl::AddRef(sa);
        sa->MarkQueued(idx);
        std::lock_guard<std::mutex> lock(self->mutex);
        self->EnqueueOpLocked(std::move(op));
    }

    static void WINAPI EnqueueSignal(DStorageQueueImpl* self, void* fence, std::uint64_t val) {
        if (!self || !fence) return;
        QueueOp op;
        op.kind = QueueOp::Kind::Signal;
        op.fence = fence;
        op.fence_value = val;
        std::lock_guard<std::mutex> lock(self->mutex);
        self->EnqueueOpLocked(std::move(op));
    }

    static void WINAPI Submit(DStorageQueueImpl* self) {
        if (!self) return;
        std::lock_guard<std::mutex> lock(self->mutex);
        if (self->closed || self->staged.empty()) return;
        self->EnsureWorkerLocked();
        while (!self->staged.empty()) {
            self->submitted.push_back(std::move(self->staged.front()));
            self->staged.pop_front();
        }
        self->cv.notify_all();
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
        const std::size_t used = self->staged.size() + self->submitted.size();
        info_out->empty_slot_count =
            used < self->desc.capacity
                ? static_cast<std::uint16_t>(self->desc.capacity - used)
                : std::uint16_t{0};
        info_out->request_count_until_auto_submit = info_out->empty_slot_count;
        info_out->reserved = 0;
    }

    static void WINAPI EnqueueSetEvent(DStorageQueueImpl* self, HANDLE h) {
        if (!self || !h) return;
        QueueOp op;
        op.kind = QueueOp::Kind::SetEvent;
        op.event_handle = h;
        std::lock_guard<std::mutex> lock(self->mutex);
        self->EnqueueOpLocked(std::move(op));
    }
};

const void* const kQueueVtable[13] = {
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
};

// ---------------------------------------------------------------------------
// IDStorageFactoryX1 (62959D11-D45F-4884-A0A3-F7862EA243AE)
// ---------------------------------------------------------------------------
struct DStorageFactoryImpl {
    const void* const* vtable = nullptr;
    std::atomic<ULONG> ref_count{1};
    std::mutex mutex;
    std::uint32_t staging_buffer_size = 0x2000000u;
    std::uint32_t scratch_buffer_size = 0x0400000u;
    std::uint32_t debug_flags = 0;
    std::uint64_t cpu_affinity = 0;
    std::vector<DStorageQueueImpl*> live_queues;

    static HRESULT WINAPI Qi(DStorageFactoryImpl* self, REFIID riid, void** ppv) {
        if (!ppv) return E_POINTER;
        if (GuidEqual(riid, __uuidof(IUnknown)) || GuidEqual(riid, kIidIDStorageFactoryX1)) {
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
        auto* q = new DStorageQueueImpl(self, *desc);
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
                                      const DSTORAGE_QUEUE_DESC1_X* desc,
                                      REFIID riid,
                                      void** ppv) {
        return CreateQueue1(self, desc, riid, ppv);
    }

    static HRESULT WINAPI OpenFile(DStorageFactoryImpl* /*self*/,
                                   const wchar_t* path,
                                   REFIID riid,
                                   void** ppv) {
        if (!path || !*path || !ppv) return E_INVALIDARG;
        *ppv = nullptr;
        const std::wstring mapped = xsx::vfs::ResolveVfsPath(path, false);
        HANDLE h = CreateFileW(mapped.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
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
        f->vtable = kFileVtable;
        f->handle = h;
        f->file_size = static_cast<std::uint64_t>(fsize.QuadPart);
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
        XSX_LOG_INFO("XCRDAPI.dll", "IDStorageFactoryX1::SetStagingBufferSize bytes=" + std::to_string(size));
        return S_OK;
    }

    static HRESULT WINAPI SetScratchBufferSize(DStorageFactoryImpl* self, std::uint32_t size) {
        if (!self) return E_INVALIDARG;
        self->scratch_buffer_size = size;
        return S_OK;
    }
};

const void* const kFactoryVtable[11] = {
    reinterpret_cast<const void*>(&DStorageFactoryImpl::Qi),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::AddRef),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::Release),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::CreateQueue),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::OpenFile),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::CreateStatusArray),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetDebugFlags),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetCpuAffinity),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetStagingBufferSize),
    reinterpret_cast<const void*>(&DStorageFactoryImpl::SetScratchBufferSize),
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
