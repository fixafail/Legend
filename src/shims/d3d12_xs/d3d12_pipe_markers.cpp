#include "shims/d3d12_xs/d3d12_pipe_markers.h"
#include "common/api_abort.h"
#include "common/logger.h"
#include "shims/d3d12_xs/d3d12_xs_telemetry.h"
#include <intrin.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <exception>
#include <utility>

namespace xsx::d3d {
namespace {
// Converts a QueryPerformanceCounter reading into queue timestamp ticks.
struct GpuClock {
    std::uint64_t gpu = 0, cpu = 0, gpu_frequency = 0, cpu_frequency = 0;
    std::uint64_t At(std::uint64_t qpc) const noexcept {
        if (!cpu_frequency) return gpu;
        const auto elapsed = qpc > cpu ? qpc - cpu : 0ULL;
        std::uint64_t high = 0;
        const auto low = _umul128(elapsed, gpu_frequency, &high);
        if (high >= cpu_frequency) return UINT64_MAX;
        std::uint64_t remainder = 0;
        return gpu + _udiv128(high, low, cpu_frequency, &remainder);
    }
};

bool Publish(const PipeMarker& mark, const GpuClock& clock) noexcept {
    if (!mark.destination) return false;
    std::uint64_t val = mark.value;
    if (mark.kind != PipeValue::literal) {
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        val = static_cast<std::uint64_t>(qpc.QuadPart);
        if (mark.kind == PipeValue::gpu_timestamp) val = clock.At(val);
    }
    __try {
        if (mark.is_64bit) {
            InterlockedExchange64(reinterpret_cast<volatile LONG64*>(mark.destination), static_cast<LONG64>(val));
        } else {
            InterlockedExchange(reinterpret_cast<volatile LONG*>(mark.destination), static_cast<LONG>(val));
        }
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}
}

void QueueGates::Wake() noexcept {
    {
        std::lock_guard lock(mutex_);
        ++epoch_;
    }
    changed_.notify_all();
}

std::uint64_t QueueGates::Epoch() const noexcept {
    std::lock_guard lock(mutex_);
    return epoch_;
}

void QueueGates::WaitChanged(std::uint64_t seen) noexcept {
    std::unique_lock lock(mutex_);
    changed_.wait(lock, [&] { return epoch_ != seen; });
}

PipeMarkerQueue::~PipeMarkerQueue() { Drain(); }

bool PipeMarkerQueue::PublishedThrough(std::uint64_t serial) const noexcept {
    // UINT64_MAX after a device removal: nothing is published any more, nothing waits for it.
    return !serial || (published_ && published_->GetCompletedValue() >= serial);
}

bool PipeMarkerQueue::Unpublished() noexcept {
    std::lock_guard lock(mutex_);
    return serial_ && !PublishedThrough(serial_);
}

void PipeMarkerQueue::Drain() {
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
    }
    changed_.notify_one();
    if (worker_.joinable()) worker_.join();
}

HRESULT PipeMarkerQueue::Enqueue(ID3D12Device* device, ID3D12CommandQueue* queue, std::vector<PipeMarker> marks,
                                 std::uint64_t* serial_out) {
    if (marks.empty()) return S_OK;
    GpuClock clock;
    if (std::any_of(marks.begin(), marks.end(), [](const PipeMarker& m) { return m.kind == PipeValue::gpu_timestamp; })) {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        clock.cpu_frequency = static_cast<std::uint64_t>(frequency.QuadPart);
        if (FAILED(queue->GetTimestampFrequency(&clock.gpu_frequency)) ||
            FAILED(queue->GetClockCalibration(&clock.gpu, &clock.cpu))) return E_FAIL;
    }
    return AfterRetirement(device, queue, [marks = std::move(marks), clock] {
        for (const auto& mark : marks) {
            if (!Publish(mark, clock)) XSX_LOG_ERROR("D3D12", "A bottom-of-pipe destination expired before GPU retirement");
        }
    }, serial_out);
}

HRESULT PipeMarkerQueue::AfterRetirement(ID3D12Device* device, ID3D12CommandQueue* queue, std::function<void()> action,
                                         std::uint64_t* serial_out) {
    std::unique_lock lock(mutex_);
    if (!retired_) {
        const auto hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&retired_));
        if (FAILED(hr)) return hr;
    }
    if (!published_) {
        const auto hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&published_));
        if (FAILED(hr)) return hr;
    }
    try {
        if (!worker_.joinable()) worker_ = std::thread(&PipeMarkerQueue::Run, this);
        jobs_.push_back({++serial_, std::move(action)});
    } catch (const std::exception&) {
        return E_OUTOFMEMORY;
    }
    const auto serial = serial_;
    const auto hr = queue->Signal(retired_.Get(), serial);
    if (FAILED(hr)) {
        jobs_.pop_back();
        return hr;
    }
    if (serial_out) *serial_out = serial;
    lock.unlock();
    changed_.notify_one();
    // No queue wait on published_: the CPU signals it later (DEC-199a).
    return S_OK;
}

void PipeMarkerQueue::Run() {
    for (;;) {
        Job job;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [this] { return closing_ || !jobs_.empty(); });
            if (jobs_.empty()) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
        }
        auto completed = retired_->GetCompletedValue();
        HRESULT wait_hr = S_OK;
        if (completed < job.serial && SUCCEEDED(wait_hr = retired_->SetEventOnCompletion(job.serial, nullptr)))
            completed = retired_->GetCompletedValue();
        if (completed >= job.serial && completed != UINT64_MAX) {
            job.publish();
        } else {
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (SUCCEEDED(retired_->GetDevice(IID_PPV_ARGS(&device)))) PollDeviceRemovedTelemetry(device.Get());
            char message[180];
            std::snprintf(message, sizeof(message), "GPU marker retirement failed: fence=%llu expected=%llu wait=0x%08lX reason=0x%08lX",
                completed, job.serial, static_cast<unsigned long>(wait_hr),
                static_cast<unsigned long>(device ? device->GetDeviceRemovedReason() : E_NOINTERFACE));
            XSX_LOG_ERROR("D3D12", message);
        }
        (void)published_->Signal(job.serial);
        if (observer_) observer_->Notify();
        if (gates_) gates_->Wake();
    }
}
namespace {
const char* ComparisonName(D3D12_COMPARISON_FUNC func) noexcept {
    switch (func) {
        case D3D12_COMPARISON_FUNC_NEVER: return "NEVER";
        case D3D12_COMPARISON_FUNC_LESS: return "LESS";
        case D3D12_COMPARISON_FUNC_EQUAL: return "EQUAL";
        case D3D12_COMPARISON_FUNC_LESS_EQUAL: return "LESS_EQUAL";
        case D3D12_COMPARISON_FUNC_GREATER: return "GREATER";
        case D3D12_COMPARISON_FUNC_NOT_EQUAL: return "NOT_EQUAL";
        case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return "GREATER_EQUAL";
        case D3D12_COMPARISON_FUNC_ALWAYS: return "ALWAYS";
        default: return nullptr;
    }
}

// The wait, its condition and the word's current value, followed by what happened.
void FormatValueWait(char* out, std::size_t capacity, const ValueWait& wait, const char* what) noexcept {
    char func[24];
    if (const char* name = ComparisonName(wait.func)) std::snprintf(func, sizeof(func), "%s", name);
    else std::snprintf(func, sizeof(func), "function %u", static_cast<unsigned>(wait.func));
    char memory[24];
    std::uint64_t value = 0;
    if (ReadGuestValue(wait.address, wait.is_64bit, value))
        std::snprintf(memory, sizeof(memory), "0x%llX", static_cast<unsigned long long>(value));
    else
        std::snprintf(memory, sizeof(memory), "<unreadable>");
    std::snprintf(out, capacity, "%s (address 0x%llX, %s reference 0x%llX mask 0x%llX, mem=%s: %s)",
                  wait.is_64bit ? "Wait64BitValueX" : "Wait32BitValueX", static_cast<unsigned long long>(wait.address), func,
                  static_cast<unsigned long long>(wait.reference), static_cast<unsigned long long>(wait.mask), memory, what);
}

const char* QueueTypeName(D3D12_COMMAND_LIST_TYPE type) noexcept {
    switch (type) {
        case D3D12_COMMAND_LIST_TYPE_DIRECT: return "DIRECT";
        case D3D12_COMMAND_LIST_TYPE_BUNDLE: return "BUNDLE";
        case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "COMPUTE";
        case D3D12_COMMAND_LIST_TYPE_COPY: return "COPY";
        case D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE: return "VIDEO_DECODE";
        case D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS: return "VIDEO_PROCESS";
        case D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE: return "VIDEO_ENCODE";
        default: return "unknown";
    }
}

// Module and offset of a guest return address.
void FormatCaller(char* out, std::size_t capacity, const void* caller) noexcept {
    HMODULE module = nullptr;
    wchar_t path[MAX_PATH]{};
    if (caller &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(caller), &module) &&
        module && GetModuleFileNameW(module, path, MAX_PATH)) {
        const wchar_t* name = std::wcsrchr(path, L'\\');
        std::snprintf(out, capacity, "%ls+0x%llX", name ? name + 1 : path,
                      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(caller) -
                                                      reinterpret_cast<std::uintptr_t>(module)));
    } else {
        std::snprintf(out, capacity, "0x%llX", static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(caller)));
    }
}

constexpr auto kStallWarning = std::chrono::seconds(5);
} // namespace

bool ValueSatisfies(std::uint64_t value, const ValueWait& wait) noexcept {
    const auto v = value & wait.mask, r = wait.reference;
    switch (wait.func) {
        case D3D12_COMPARISON_FUNC_NEVER: return false;
        case D3D12_COMPARISON_FUNC_LESS: return v < r;
        case D3D12_COMPARISON_FUNC_EQUAL: return v == r;
        case D3D12_COMPARISON_FUNC_LESS_EQUAL: return v <= r;
        case D3D12_COMPARISON_FUNC_GREATER: return v > r;
        case D3D12_COMPARISON_FUNC_NOT_EQUAL: return v != r;
        case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return v >= r;
        case D3D12_COMPARISON_FUNC_ALWAYS: return true;
        default: return false;
    }
}

const char* UnsatisfiableReason(const ValueWait& wait) noexcept {
    // The masked word takes every value whose bits lie within the mask, up to top.
    const std::uint64_t top = wait.mask & (wait.is_64bit ? UINT64_MAX : 0xFFFFFFFFULL);
    const auto r = wait.reference;
    switch (wait.func) {
        case D3D12_COMPARISON_FUNC_NEVER: return "NEVER is never satisfied";
        case D3D12_COMPARISON_FUNC_LESS: return r == 0 ? "no masked value is less than 0" : nullptr;
        case D3D12_COMPARISON_FUNC_EQUAL: return (r & ~top) ? "the reference has bits outside the mask" : nullptr;
        case D3D12_COMPARISON_FUNC_NOT_EQUAL: return top == 0 && r == 0 ? "the mask leaves only the reference value" : nullptr;
        case D3D12_COMPARISON_FUNC_GREATER: return r >= top ? "no masked value is greater than the reference" : nullptr;
        case D3D12_COMPARISON_FUNC_GREATER_EQUAL: return r > top ? "the reference exceeds every masked value" : nullptr;
        case D3D12_COMPARISON_FUNC_LESS_EQUAL:
        case D3D12_COMPARISON_FUNC_ALWAYS: return nullptr;
        default: return "unknown comparison function";
    }
}

bool ReadGuestValue(std::uintptr_t address, bool is_64bit, std::uint64_t& value) noexcept {
    __try {
        value = is_64bit ? *reinterpret_cast<const volatile std::uint64_t*>(address)
                         : *reinterpret_cast<const volatile std::uint32_t*>(address);
        return true;
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION || GetExceptionCode() == EXCEPTION_IN_PAGE_ERROR ||
                        GetExceptionCode() == EXCEPTION_GUARD_PAGE
                    ? EXCEPTION_EXECUTE_HANDLER
                    : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
}

void AbortValueWait(const ValueWait& wait, const char* reason) noexcept {
    char method[320];
    FormatValueWait(method, sizeof(method), wait, reason);
    xsx::AbortUnimplementedApi("ID3D12GraphicsCommandList", wait.is_64bit ? 74u : 73u, method, wait.caller);
}

ValueWaitWatcher::ValueWaitWatcher(QueueGates* gates) : gates_(gates) {
    char text[32]{};
    const DWORD length = GetEnvironmentVariableA("XSX_VALUE_WAIT_DEADLOCK_MS", text, sizeof(text));
    if (length == 0) return;
    char* end = nullptr;
    const auto ms = length < sizeof(text) ? std::strtoull(text, &end, 10) : 0ULL;
    if (length < sizeof(text) && end != text && *end == '\0') {
        deadlock_grace_ = std::chrono::milliseconds((std::min)(ms, 86400000ULL));
    } else {
        XSX_LOG_WARN("D3D12", "XSX_VALUE_WAIT_DEADLOCK_MS is not a number of milliseconds; value waits use 5000");
    }
}

ValueWaitWatcher::~ValueWaitWatcher() { Drain(); }

void ValueWaitWatcher::Drain() {
    HANDLE registered = nullptr;
    {
        std::lock_guard lock(mutex_);
        closing_ = true;
        registered = std::exchange(reached_wait_, nullptr);
    }
    // Waits for a running callback, which takes mutex_.
    if (registered) (void)UnregisterWaitEx(registered, INVALID_HANDLE_VALUE);
    changed_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard lock(mutex_);
    std::size_t open = 0;
    for (const auto& [id, queue] : queues_) open += queue.tickets.size();
    if (open) {
        char line[120];
        std::snprintf(line, sizeof(line), "%zu value waits were still open when the device closed", open);
        XSX_LOG_ERROR("D3D12", line);
    }
    // The fences go before the native device.
    queues_.clear();
    if (reached_event_) {
        CloseHandle(reached_event_);
        reached_event_ = nullptr;
    }
}

void ValueWaitWatcher::Notify() {
    {
        std::lock_guard lock(mutex_);
        dirty_ = true;
    }
    changed_.notify_one();
}

void CALLBACK ValueWaitWatcher::OnReached(void* context, BOOLEAN) { static_cast<ValueWaitWatcher*>(context)->Notify(); }

std::uint64_t ValueWaitWatcher::AddQueue(D3D12_COMMAND_LIST_TYPE type) {
    std::lock_guard lock(mutex_);
    const auto id = ++next_queue_;
    queues_[id].type = type;
    return id;
}

void ValueWaitWatcher::RemoveQueue(std::uint64_t queue) {
    std::lock_guard lock(mutex_);
    const auto it = queues_.find(queue);
    if (it == queues_.end()) return;
    Prune(it->second);
    it->second.deferred_writes.clear();
    it->second.deferred_waits.clear();
    if (it->second.tickets.empty() && it->second.writes.empty()) queues_.erase(it);
    else it->second.removed = true;
}

// Writes the queue makes after its open tickets: a ticket that one of them satisfies has a producer
// on its own queue.
void ValueWaitWatcher::NoteLaterWrites(Queue& queue, const std::vector<GuestWrite>& writes) {
    for (const auto& write : writes) {
        if (write.copy || write.kind != PipeValue::literal) continue;
        for (auto& ticket : queue.tickets) {
            if (ticket.wait.address == write.address && write.bytes == (ticket.wait.is_64bit ? 8u : 4u) &&
                ValueSatisfies(write.value, ticket.wait))
                ticket.same_queue_producer = true;
        }
    }
}

void ValueWaitWatcher::SetDeferred(std::uint64_t queue, std::vector<GuestWrite> writes, std::vector<DeferredFenceWait> waits) {
    std::lock_guard lock(mutex_);
    const auto it = queues_.find(queue);
    if (it == queues_.end()) return;
    auto& q = it->second;
    // Every held operation follows the queue's open tickets.
    NoteLaterWrites(q, writes);
    q.deferred_writes = std::move(writes);
    q.deferred_waits = std::move(waits);
}

void ValueWaitWatcher::Prune(Queue& queue) {
    if (queue.published) {
        const auto done = queue.published->GetCompletedValue();
        while (!queue.writes.empty() && queue.writes.front().serial <= done) queue.writes.pop_front();
    }
    std::erase_if(queue.title_waits, [](const TitleWait& w) { return w.fence->GetCompletedValue() >= w.value; });
}

void ValueWaitWatcher::RecordWrites(std::uint64_t queue, ID3D12Fence* published, std::uint64_t serial,
                                    const std::vector<GuestWrite>& writes) {
    if (writes.empty()) return;
    std::lock_guard lock(mutex_);
    const auto it = queues_.find(queue);
    if (it == queues_.end()) return;
    auto& q = it->second;
    if (!q.published) q.published = published;
    q.last_serial = (std::max)(q.last_serial, serial);
    for (const auto& write : writes) q.writes.push_back({++q.order, serial, write});
    // Published only after every open ticket of this queue has been released.
    NoteLaterWrites(q, writes);
    Prune(q);
}

void ValueWaitWatcher::RecordQueueWait(std::uint64_t queue, ID3D12Fence* fence, std::uint64_t value) {
    if (!fence || fence->GetCompletedValue() >= value) return;
    std::lock_guard lock(mutex_);
    const auto it = queues_.find(queue);
    if (it == queues_.end()) return;
    it->second.title_waits.push_back({fence, value, ++it->second.order});
}

ValueWaitGate ValueWaitWatcher::Submit(ID3D12Device* device, std::uint64_t queue, ID3D12CommandQueue* native,
                                       const ValueWait& wait) {
    const std::uint64_t bytes = wait.is_64bit ? 8u : 4u;
    std::unique_lock lock(mutex_);
    if (closing_) AbortValueWait(wait, "the device is closing");
    const auto it = queues_.find(queue);
    if (it == queues_.end()) AbortValueWait(wait, "the queue is not registered for value waits");
    auto& q = it->second;
    Prune(q);
    // The newest write of this queue to the word that is not yet in memory.
    const Write* newest = nullptr;
    for (auto w = q.writes.rbegin(); w != q.writes.rend(); ++w) {
        if (w->write.address < wait.address + bytes && wait.address < w->write.address + w->write.bytes) {
            newest = &*w;
            break;
        }
    }
    // An open ticket or title fence wait after that write may hold the queue while other producers
    // change the word, so then only the watcher decides.
    const auto after = newest ? newest->order : 0ULL;
    bool held = !q.tickets.empty() && q.tickets.back().order > after;
    for (const auto& title_wait : q.title_waits) held |= title_wait.order > after;
    if (!held && newest) {
        // The queue's later work waits for its publication (DEC-199a).
        const auto& w = newest->write;
        if (!w.copy && w.kind == PipeValue::literal && w.address == wait.address && w.bytes == bytes &&
            ValueSatisfies(w.value, wait)) {
            ++stats_.fifo;
            return {0, newest->serial};
        }
    } else if (!held) {
        std::uint64_t value = 0;
        if (!ReadGuestValue(wait.address, wait.is_64bit, value)) AbortValueWait(wait, "address not readable");
        if (ValueSatisfies(value, wait)) {
            ++stats_.immediate;
            return {};
        }
    }
    if (!q.reached && FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&q.reached)))) {
        q.reached.Reset();
        AbortValueWait(wait, "the reached fence could not be created");
    }
    if (!reached_event_ && !(reached_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr)))
        AbortValueWait(wait, "the watcher event could not be created");
    if (!reached_wait_ && !RegisterWaitForSingleObject(&reached_wait_, reached_event_, &ValueWaitWatcher::OnReached, this,
                                                       INFINITE, WT_EXECUTEDEFAULT)) {
        reached_wait_ = nullptr;
        AbortValueWait(wait, "the watcher event could not be registered");
    }
    Ticket ticket;
    ticket.value = ++q.next_ticket;
    ticket.order = ++q.order;
    ticket.wait = wait;
    if (newest) {
        ticket.prerequisite = q.published;
        ticket.prerequisite_value = newest->serial;
    }
    // Only a signal: the queue's later work stays in user mode until the watcher releases the ticket.
    if (FAILED(native->Signal(q.reached.Get(), ticket.value))) AbortValueWait(wait, "the queue could not signal the reached fence");
    if (FAILED(q.reached->SetEventOnCompletion(ticket.value, reached_event_)))
        AbortValueWait(wait, "the reached fence could not wake the watcher");
    const ValueWaitGate gate{ticket.value, 0};
    q.tickets.push_back(std::move(ticket));
    // Operations the queue already holds come after the ticket.
    NoteLaterWrites(q, q.deferred_writes);
    ++stats_.tickets;
    if (!worker_.joinable()) {
        try {
            worker_ = std::thread(&ValueWaitWatcher::Run, this);
        } catch (const std::exception&) {
            AbortValueWait(wait, "the watcher thread could not start");
        }
    }
    dirty_ = true;
    lock.unlock();
    changed_.notify_one();
    return gate;
}

bool ValueWaitWatcher::Settled(std::uint64_t queue, std::span<const ValueWait> waits, std::span<const GuestWrite> pending) {
    std::lock_guard lock(mutex_);
    if (closing_) return false;
    const auto it = queues_.find(queue);
    if (it == queues_.end()) return false;
    auto& q = it->second;
    Prune(q);
    if (!q.tickets.empty() || !q.title_waits.empty()) return false;
    const auto overlaps = [](const GuestWrite& w, std::uintptr_t address, std::uint64_t bytes) {
        return w.address < address + bytes && address < w.address + w.bytes;
    };
    for (const auto& wait : waits) {
        const std::uint64_t bytes = wait.is_64bit ? 8u : 4u;
        for (const auto& w : q.writes)
            if (overlaps(w.write, wait.address, bytes)) return false;
        for (const auto& w : pending)
            if (overlaps(w, wait.address, bytes)) return false;
        std::uint64_t value = 0;
        // Submit reports an unreadable word.
        if (!ReadGuestValue(wait.address, wait.is_64bit, value) || !ValueSatisfies(value, wait)) return false;
    }
    stats_.immediate += waits.size();
    return true;
}

bool ValueWaitWatcher::Released(std::uint64_t queue, std::uint64_t ticket) const {
    std::lock_guard lock(mutex_);
    const auto it = queues_.find(queue);
    return it == queues_.end() || it->second.released >= ticket;
}

ValueWaitWatcher::Stats ValueWaitWatcher::GetStats() const {
    std::lock_guard lock(mutex_);
    return stats_;
}

// Other queues that may still write guest memory: open tickets, unpublished writes or writes of
// operations held in user mode.
bool ValueWaitWatcher::OthersPending(std::uint64_t queue) const {
    for (const auto& [id, q] : queues_) {
        if (id == queue) continue;
        if (!q.tickets.empty() || !q.deferred_writes.empty()) return true;
        if (q.published && q.published->GetCompletedValue() < q.last_serial) return true;
    }
    return false;
}

void ValueWaitWatcher::LogStall(std::uint64_t queue, const Queue& owner, const Ticket& ticket) const {
    char wait[320], caller[160], line[640];
    FormatValueWait(wait, sizeof(wait), ticket.wait, "the queue has waited 5 s for guest memory");
    FormatCaller(caller, sizeof(caller), ticket.wait.caller);
    std::snprintf(line, sizeof(line), "%s on queue %llu (%s), ticket %llu, caller %s, same_queue_producer=%d", wait,
                  static_cast<unsigned long long>(queue), QueueTypeName(owner.type),
                  static_cast<unsigned long long>(ticket.value), caller, ticket.same_queue_producer ? 1 : 0);
    XSX_LOG_WARN("D3D12", line);
    const std::uint64_t bytes = ticket.wait.is_64bit ? 8u : 4u;
    for (const auto& [id, q] : queues_) {
        // Unpublished writes that touch the waited word, the queue's held ones last; the newest one's
        // value when it is a literal.
        std::size_t hits = 0;
        char newest[48] = "";
        const auto count = [&](const GuestWrite& w) {
            if (w.address >= ticket.wait.address + bytes || ticket.wait.address >= w.address + w.bytes) return;
            ++hits;
            if (w.copy) std::snprintf(newest, sizeof(newest), ", newest a copy");
            else if (w.kind != PipeValue::literal) std::snprintf(newest, sizeof(newest), ", newest a timestamp");
            else std::snprintf(newest, sizeof(newest), ", newest 0x%llX", static_cast<unsigned long long>(w.value));
        };
        for (const auto& w : q.writes) count(w.write);
        for (const auto& w : q.deferred_writes) count(w);
        char head[160] = "";
        if (!q.tickets.empty()) {
            const auto& first = q.tickets.front();
            const char* func = ComparisonName(first.wait.func);
            std::snprintf(head, sizeof(head), " (oldest 0x%llX %s 0x%llX, %s)", static_cast<unsigned long long>(first.wait.address),
                          func ? func : "?", static_cast<unsigned long long>(first.wait.reference),
                          first.reached ? "reached" : "not reached");
        }
        char title[96] = "";
        ID3D12Fence* oldest_fence = nullptr;
        std::uint64_t oldest_value = 0;
        if (!q.title_waits.empty()) {
            oldest_fence = q.title_waits.front().fence.Get();
            oldest_value = q.title_waits.front().value;
        } else if (!q.deferred_waits.empty()) {
            oldest_fence = q.deferred_waits.front().fence.Get();
            oldest_value = q.deferred_waits.front().value;
        }
        if (oldest_fence) {
            std::snprintf(title, sizeof(title), " (oldest fence at %llu of %llu)",
                          static_cast<unsigned long long>(oldest_fence->GetCompletedValue()),
                          static_cast<unsigned long long>(oldest_value));
        }
        char entry[720];
        std::snprintf(entry, sizeof(entry),
                      "  value-wait queue %llu (%s%s): tickets=%zu%s writes=%zu (on the word %zu%s) title_waits=%zu%s "
                      "published=%llu/%llu held in user mode: writes=%zu title_waits=%zu",
                      static_cast<unsigned long long>(id), QueueTypeName(q.type), q.removed ? ", released" : "",
                      q.tickets.size(), head, q.writes.size() + q.deferred_writes.size(), hits, newest,
                      q.title_waits.size() + q.deferred_waits.size(), title,
                      static_cast<unsigned long long>(q.published ? q.published->GetCompletedValue() : 0ULL),
                      static_cast<unsigned long long>(q.last_serial), q.deferred_writes.size(), q.deferred_waits.size());
        XSX_LOG_WARN("D3D12", entry);
    }
}

bool ValueWaitWatcher::Evaluate() {
    const auto now = std::chrono::steady_clock::now();
    bool released = false;
    for (auto it = queues_.begin(); it != queues_.end();) {
        auto& [id, q] = *it;
        Prune(q);
        // Only the oldest ticket can be reached: the queue waits on it before the next one.
        while (!q.tickets.empty()) {
            auto& ticket = q.tickets.front();
            const auto reached = q.reached->GetCompletedValue();
            if (reached == UINT64_MAX) {
                if (!q.device_removed) XSX_LOG_ERROR("D3D12", "A queue with an open value wait lost its device");
                q.device_removed = true;
                break;
            }
            if (reached < ticket.value) break;
            if (ticket.prerequisite && ticket.prerequisite->GetCompletedValue() < ticket.prerequisite_value) break;
            if (!ticket.reached) {
                ticket.reached = true;
                ticket.reached_at = now;
            }
            std::uint64_t value = 0;
            if (!ReadGuestValue(ticket.wait.address, ticket.wait.is_64bit, value))
                AbortValueWait(ticket.wait, "address became unreadable while waiting");
            if (!ValueSatisfies(value, ticket.wait)) {
                if (!ticket.warned && now - ticket.reached_at >= kStallWarning) {
                    ticket.warned = true;
                    LogStall(id, q, ticket);
                }
                // Only a write this queue submitted after the wait would satisfy it, and nothing
                // else is left to write: the queue can never get there.
                if (!ticket.same_queue_producer || OthersPending(id)) {
                    ticket.deadlocked = false;
                } else if (!ticket.deadlocked) {
                    ticket.deadlocked = true;
                    ticket.deadlocked_since = now;
                }
                if (ticket.deadlocked && now - ticket.deadlocked_since >= deadlock_grace_)
                    AbortValueWait(ticket.wait, "deadlocked: only a later submission on the same queue writes a satisfying value");
                break;
            }
            // The queue submits its held work once the gates wake it.
            q.released = ticket.value;
            released = true;
            q.tickets.pop_front();
            ++stats_.satisfied;
        }
        if (q.removed && q.tickets.empty() && q.writes.empty()) it = queues_.erase(it);
        else ++it;
    }
    return released;
}

void ValueWaitWatcher::Run() {
    std::unique_lock lock(mutex_);
    while (!closing_) {
        dirty_ = false;
        if (Evaluate() && gates_) {
            // Outside mutex_: the woken queues take their own locks and then call back into the watcher.
            lock.unlock();
            gates_->Wake();
            lock.lock();
        }
        if (closing_ || dirty_) continue;
        const bool open = std::any_of(queues_.begin(), queues_.end(), [](const auto& entry) { return !entry.second.tickets.empty(); });
        // Polling covers words that the CPU writes; without open tickets nothing is polled.
        if (open) changed_.wait_for(lock, std::chrono::milliseconds(1), [this] { return closing_ || dirty_; });
        else changed_.wait(lock, [this] { return closing_ || dirty_; });
    }
}
} // namespace xsx::d3d
