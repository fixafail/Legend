#include "shims/xgameruntime/task_queue.h"
#include "common/logger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace xsx::xgr {

struct XTaskQueuePortObject {
    struct Item {
        std::function<void(bool canceled)> fn;
        bool canceled = false;
    };

    struct Monitor {
        std::uint64_t token = 0;
        void* context = nullptr;
        XTaskQueueMonitorCallback callback = nullptr;
        XTaskQueueHandle owner_queue = nullptr;
        XTaskQueuePort port_kind = XTaskQueuePort::Work;
    };

    explicit XTaskQueuePortObject(XTaskQueueDispatchMode m) : mode(m) {}

    XTaskQueueDispatchMode mode;
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Item> queue;
    std::vector<Monitor> monitors;
    std::atomic<std::uint32_t> ref_count{1};
    bool terminating = false;
    bool terminated = false;
    std::size_t in_flight = 0;
    std::condition_variable empty_cv;
    // PKT-31 (C-05): a SerializedThreadPool port runs its own items one at a time, in order; different ports run in
    // parallel (before, every serialized port of the process shared one worker thread).
    std::deque<Item> serial_pending;
    bool serial_running = false;
};

struct XTaskQueueObject {
    XTaskQueuePortObject* work_port = nullptr;
    XTaskQueuePortObject* completion_port = nullptr;
    std::atomic<std::uint32_t> ref_count{1};
    // AUD-31 (A31-03): termination as in the GDK's TaskQueue: a termination entry runs behind the pending items on the
    // work port, then one on the completion port; the title's callback runs there, and Terminate(wait) returns after it.
    std::mutex term_mutex;
    std::condition_variable term_cv;
    bool terminating = false;
    bool terminated = false;
};

namespace {

constexpr std::uint64_t kAsyncMagic = 0x5853584153594E43ULL; // "XSXASYNC"

struct AsyncBlockInternal {
    std::uint64_t magic;
    std::uint64_t generation;
    void* state_ptr;
    std::uint64_t reserved;
};
static_assert(sizeof(AsyncBlockInternal) <= sizeof(XAsyncBlock::internal));

struct AsyncState {
    XAsyncBlock* async = nullptr;
    std::uint64_t generation = 0;
    const void* identity = nullptr;
    const char* identity_name = nullptr;
    XAsyncProvider provider = nullptr;
    XTaskQueueHandle queue = nullptr;
    void* user_context = nullptr;
    std::vector<std::uint8_t> allocated_context;
    bool uses_allocated_context = false;

    std::mutex mutex;
    std::condition_variable cv;
    HRESULT status = E_PENDING;
    std::size_t result_size = 0;
    std::vector<std::uint8_t> payload;
    TaskQueueEngine::CopyPayload copy_payload = nullptr;
    bool has_payload = false;
    std::atomic<bool> cancelled{false};
    bool scheduled = false;
    bool cleanup_called = false;
};

struct DelayedWork {
    std::chrono::steady_clock::time_point due;
    XTaskQueuePortObject* port = nullptr;
    std::function<void(bool canceled)> fn;
};

struct WaiterContext {
    std::uint64_t token = 0;
    HANDLE wait_handle = nullptr;
    HANDLE wait_object = nullptr;
    XTaskQueueObject* queue = nullptr;
    XTaskQueuePortObject* port = nullptr;
    XTaskQueuePort port_kind = XTaskQueuePort::Work;
    void* context = nullptr;
    XTaskQueueCallback callback = nullptr;
    std::atomic<bool> active{true};
};

thread_local XTaskQueuePortObject* g_executing_port = nullptr;
// AUD-31 (A31-09): set while this thread runs a task-queue pool job; Shutdown does not wait for its own job.
thread_local bool t_in_pool_job = false;

struct EngineState {
    std::mutex mutex;
    bool initialized = false;
    bool stopping = false;

    XTaskQueueObject* process_default_queue = nullptr;

    // PKT-31 (C-05): thread-pool ports run on the Windows thread pool, which grows while callbacks block, like the
    // console's. Before, all of them shared two fixed workers: two callbacks that waited for a third deadlocked.
    std::mutex pool_mutex;
    std::condition_variable pool_idle_cv;
    std::size_t pool_outstanding = 0;
    // AUD-31 (A31-10): the title's callbacks run on a thread pool of their own, not on the process's default pool,
    // which D3D12, DXGI and Windows components share: thread state a callback changes (MXCSR, priority, affinity,
    // description) stays with the title's threads.
    PTP_POOL tp_pool = nullptr;
    TP_CALLBACK_ENVIRON tp_env{};
    bool tp_ready = false;

    std::mutex timer_mutex;
    std::condition_variable timer_cv;
    std::vector<DelayedWork> timers;
    std::thread timer_worker;

    bool workers_started = false;

    std::mutex async_mutex;
    std::uint64_t next_generation = 1;
    std::unordered_map<XAsyncBlock*, std::shared_ptr<AsyncState>> async_map;

    std::mutex token_mutex;
    std::uint64_t next_token = 1;
    std::vector<WaiterContext*> waiters;
};

EngineState g_engine;

void PortAddRef(XTaskQueuePortObject* p) {
    if (p) p->ref_count.fetch_add(1, std::memory_order_relaxed);
}

void PortRelease(XTaskQueuePortObject* p) {
    if (p && p->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        delete p;
    }
}

void QueueAddRef(XTaskQueueObject* q) {
    if (q) q->ref_count.fetch_add(1, std::memory_order_relaxed);
}

void QueueRelease(XTaskQueueObject* q) {
    if (q && q->ref_count.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        PortRelease(q->work_port);
        PortRelease(q->completion_port);
        delete q;
    }
}

// Runs one item of a port: canceled when the item was or its port is terminating. Each item holds a port reference
// and one in_flight count, both released here.
void RunPortItem(XTaskQueuePortObject* port, XTaskQueuePortObject::Item& item) {
    bool exec_canceled = false;
    {
        std::lock_guard<std::mutex> plock(port->mutex);
        exec_canceled = item.canceled || port->terminating;
    }
    if (item.fn) {
        XTaskQueuePortObject* const outer = g_executing_port;
        g_executing_port = port;
        // AUD-31 (A31-08): an exception from an item (an internal step out of memory) left the Windows thread pool's
        // callback and ended the process; the bookkeeping below never ran and the port stayed busy for good.
        try {
            item.fn(exec_canceled);
        } catch (...) {
            XSX_LOG_ERROR("xgameruntime.dll", "A task queue item threw; it ends, the port goes on");
        }
        g_executing_port = outer;
    }
    {
        std::lock_guard<std::mutex> plock(port->mutex);
        if (port->in_flight > 0) --port->in_flight;
        if (port->in_flight == 0) port->empty_cv.notify_all();
    }
    PortRelease(port);
}

// PKT-31 (C-05): one submission to the Windows thread pool: a thread-pool item, or the drain of a serialized port.
struct PoolJob {
    XTaskQueuePortObject* port = nullptr;
    XTaskQueuePortObject::Item item;
    bool serialized = false; // drains port->serial_pending; holds its own port reference
};

void FinishPoolJob() {
    std::lock_guard<std::mutex> lock(g_engine.pool_mutex);
    if (g_engine.pool_outstanding > 0 && --g_engine.pool_outstanding == 0) g_engine.pool_idle_cv.notify_all();
}

void RunPoolJob(PoolJob* raw) {
    std::unique_ptr<PoolJob> job(raw);
    const bool outer_in_job = t_in_pool_job;
    t_in_pool_job = true;
    if (!job->serialized) {
        RunPortItem(job->port, job->item);
    } else {
        XTaskQueuePortObject* const port = job->port;
        for (;;) {
            XTaskQueuePortObject::Item item;
            {
                std::lock_guard<std::mutex> plock(port->mutex);
                if (port->serial_pending.empty()) {
                    port->serial_running = false;
                    break;
                }
                item = std::move(port->serial_pending.front());
                port->serial_pending.pop_front();
            }
            RunPortItem(port, item);
        }
        PortRelease(port);
    }
    t_in_pool_job = outer_in_job;
    FinishPoolJob();
}

void CALLBACK PoolCallback(PTP_CALLBACK_INSTANCE instance, void* context) {
    // Title callbacks may block for long (waits, I/O); the pool adds threads instead of queuing behind them.
    CallbackMayRunLong(instance);
    RunPoolJob(static_cast<PoolJob*>(context));
}

void EnsureTitleThreadPoolLocked() {
    if (g_engine.tp_ready) return;
    g_engine.tp_pool = CreateThreadpool(nullptr);
    if (g_engine.tp_pool) {
        // As many threads as the process's default pool allows; callbacks that block do not starve the others (C-05).
        SetThreadpoolThreadMaximum(g_engine.tp_pool, 512u);
        (void)SetThreadpoolThreadMinimum(g_engine.tp_pool, 2u);
        InitializeThreadpoolEnvironment(&g_engine.tp_env);
        SetThreadpoolCallbackPool(&g_engine.tp_env, g_engine.tp_pool);
    } else {
        XSX_LOG_ERROR("xgameruntime.dll", "CreateThreadpool failed; task queue callbacks use the process's default pool");
    }
    g_engine.tp_ready = true;
}

// The job is counted in pool_outstanding before it is handed on; every path below runs it exactly once.
void SubmitPoolJob(std::unique_ptr<PoolJob> job) {
    {
        std::lock_guard<std::mutex> lock(g_engine.pool_mutex);
        ++g_engine.pool_outstanding;
        EnsureTitleThreadPoolLocked();
    }
    PTP_CALLBACK_ENVIRON env = g_engine.tp_pool ? &g_engine.tp_env : nullptr;
    if (TrySubmitThreadpoolCallback(&PoolCallback, job.get(), env)) {
        job.release();
        return;
    }
    // The thread pool refused the callback (out of resources): the job still runs, on a thread of its own.
    XSX_LOG_ERROR("xgameruntime.dll", "TrySubmitThreadpoolCallback failed; a task queue item runs on a dedicated thread");
    try {
        std::thread([raw = job.get()] { RunPoolJob(raw); }).detach();
        job.release();
        return;
    } catch (...) {
        // AUD-31 (A31-07): std::thread throws system_error or bad_alloc; either way the job has no thread.
    }
    XSX_LOG_ERROR("xgameruntime.dll", "No thread for a task queue item; it runs on the submitting thread");
    RunPoolJob(job.release()); // last resort, so that the port, in_flight and Shutdown stay consistent
}

HRESULT EnqueueToPort(XTaskQueueObject* queue,
                      XTaskQueuePortObject* port,
                      XTaskQueuePort port_kind,
                      std::function<void(bool canceled)> fn,
                      bool after_termination = false);

void TimerWorkerLoop() {
    while (true) {
        DelayedWork ready;
        bool has_ready = false;
        std::vector<DelayedWork> cancelled_timers;
        {
            std::unique_lock<std::mutex> lock(g_engine.timer_mutex);
            while (!g_engine.stopping) {
                if (g_engine.timers.empty()) {
                    g_engine.timer_cv.wait(lock);
                    continue;
                }
                auto earliest = std::min_element(
                    g_engine.timers.begin(), g_engine.timers.end(),
                    [](const DelayedWork& a, const DelayedWork& b) { return a.due < b.due; });
                const auto now = std::chrono::steady_clock::now();
                if (earliest->due <= now) {
                    ready = std::move(*earliest);
                    g_engine.timers.erase(earliest);
                    has_ready = true;
                    break;
                }
                g_engine.timer_cv.wait_until(lock, earliest->due);
            }
            if (g_engine.stopping && !has_ready) {
                cancelled_timers.swap(g_engine.timers);
            }
        }
        if (has_ready && ready.port) {
            (void)EnqueueToPort(nullptr, ready.port, XTaskQueuePort::Work, std::move(ready.fn), true);
            PortRelease(ready.port);
        } else if (!cancelled_timers.empty()) {
            for (auto& t : cancelled_timers) {
                if (t.fn) t.fn(true);
                PortRelease(t.port);
            }
            return;
        } else if (g_engine.stopping) {
            return;
        }
    }
}

void CALLBACK WaiterOsCallback(PVOID param, BOOLEAN /*timer_or_wait_fired*/) {
    auto* ctx = static_cast<WaiterContext*>(param);
    if (!ctx || !ctx->active.load(std::memory_order_acquire)) {
        return;
    }
    XTaskQueueCallback cb = ctx->callback;
    void* user_ctx = ctx->context;
    // A terminated port takes no new item (E_ABORT); Terminate already delivered this waiter's canceled callback.
    (void)EnqueueToPort(ctx->queue, ctx->port, ctx->port_kind, [cb, user_ctx](bool canceled) {
        if (cb) {
            cb(user_ctx, canceled);
        }
    });
}

void DestroyWaiterContext(WaiterContext* ctx) {
    if (!ctx) return;
    ctx->active.store(false, std::memory_order_release);
    if (ctx->wait_object) {
        UnregisterWaitEx(ctx->wait_object, INVALID_HANDLE_VALUE);
        ctx->wait_object = nullptr;
    }
    if (ctx->port) PortRelease(ctx->port);
    if (ctx->queue) QueueRelease(ctx->queue);
    delete ctx;
}

void EnsureWorkersStarted() {
    std::lock_guard<std::mutex> lock(g_engine.mutex);
    if (g_engine.workers_started || g_engine.stopping) {
        return;
    }
    g_engine.workers_started = true;
    g_engine.timer_worker = std::thread(TimerWorkerLoop);
}

XTaskQueueObject* ResolveQueueOrDefault(XTaskQueueHandle queue) {
    if (queue) {
        QueueAddRef(queue);
        return queue;
    }
    std::lock_guard<std::mutex> lock(g_engine.mutex);
    if (!g_engine.process_default_queue) {
        auto* wp = new XTaskQueuePortObject(XTaskQueueDispatchMode::ThreadPool);
        auto* cp = new XTaskQueuePortObject(XTaskQueueDispatchMode::ThreadPool);
        auto* q = new XTaskQueueObject();
        q->work_port = wp;
        q->completion_port = cp;
        g_engine.process_default_queue = q;
    }
    QueueAddRef(g_engine.process_default_queue);
    return g_engine.process_default_queue;
}

void NotifyMonitors(XTaskQueuePortObject* port, XTaskQueueObject* queue, XTaskQueuePort port_kind) {
    std::vector<XTaskQueuePortObject::Monitor> copy;
    {
        std::lock_guard<std::mutex> lock(port->mutex);
        copy = port->monitors;
    }
    for (const auto& m : copy) {
        if (m.callback) {
            m.callback(m.context, queue ? queue : m.owner_queue, port_kind);
        }
    }
}

// Queues one item. A terminating or terminated port refuses new items with E_ABORT and does not call them, as the
// GDK's TaskQueuePortImpl::QueueItem does (AUD-31, A31-04). Items the engine itself owes the title after a termination
// began (a timer that came due, an XAsync completion, a waiter's cancellation) pass after_termination: they run on the
// port's normal dispatch with canceled set, never on the caller's thread.
HRESULT EnqueueToPort(XTaskQueueObject* queue,
                      XTaskQueuePortObject* port,
                      XTaskQueuePort port_kind,
                      std::function<void(bool canceled)> fn,
                      bool after_termination) {
    if (!port || !fn) return E_INVALIDARG;
    std::unique_ptr<PoolJob> job;
    XTaskQueueDispatchMode mode;
    {
        std::lock_guard<std::mutex> lock(port->mutex);
        mode = port->mode;
    }
    if (mode == XTaskQueueDispatchMode::ThreadPool || mode == XTaskQueueDispatchMode::SerializedThreadPool) {
        // Allocated before any state changes, so that out of memory leaves the port as it was (AUD-31, A31-07).
        try {
            job = std::make_unique<PoolJob>();
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        EnsureWorkersStarted();
    }
    bool run_inline = false;
    bool start_drain = false;
    {
        // AUD-31 (A31-06): the termination check and the in_flight count are one step; a Terminate that starts
        // between them would otherwise finish before this item runs.
        std::lock_guard<std::mutex> lock(port->mutex);
        if ((port->terminating || port->terminated) && !after_termination) return E_ABORT;
        const bool canceled = port->terminating || port->terminated;
        switch (mode) {
        case XTaskQueueDispatchMode::Immediate:
            run_inline = true;
            break;
        case XTaskQueueDispatchMode::Manual:
            port->queue.push_back(XTaskQueuePortObject::Item{std::move(fn), canceled});
            port->cv.notify_one();
            break;
        case XTaskQueueDispatchMode::SerializedThreadPool:
            ++port->in_flight;
            port->serial_pending.push_back(XTaskQueuePortObject::Item{std::move(fn), canceled});
            start_drain = !port->serial_running;
            port->serial_running = true;
            break;
        default:
            ++port->in_flight;
            job->item = XTaskQueuePortObject::Item{std::move(fn), canceled};
            break;
        }
    }
    if (run_inline) {
        bool canceled = false;
        {
            std::lock_guard<std::mutex> lock(port->mutex);
            canceled = port->terminating || port->terminated;
        }
        fn(canceled);
        return S_OK;
    }
    if (mode == XTaskQueueDispatchMode::Manual) {
        NotifyMonitors(port, queue, port_kind);
        return S_OK;
    }
    if (mode == XTaskQueueDispatchMode::SerializedThreadPool) {
        PortAddRef(port); // the item's reference
        if (start_drain) {
            PortAddRef(port); // the drain's own reference
            job->port = port;
            job->serialized = true;
            SubmitPoolJob(std::move(job));
        }
        return S_OK;
    }
    PortAddRef(port);
    job->port = port;
    SubmitPoolJob(std::move(job));
    return S_OK;
}

std::shared_ptr<AsyncState> LookupAsyncState(XAsyncBlock* async) {
    if (!async) return nullptr;
    AsyncBlockInternal bi{};
    std::memcpy(&bi, async->internal, sizeof(bi));
    std::lock_guard<std::mutex> lock(g_engine.async_mutex);
    auto it = g_engine.async_map.find(async);
    if (it == g_engine.async_map.end()) {
        return nullptr;
    }
    if (bi.magic != kAsyncMagic || bi.generation != it->second->generation) {
        return nullptr;
    }
    return it->second;
}

void TraceAsync(const char* action, const AsyncState& state, HRESULT hr) {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_TASKS", nullptr, 0) != 0;
    if (!enabled) return;
    static std::atomic<unsigned> samples{};
    if (samples.fetch_add(1, std::memory_order_relaxed) >= 2048) return;
    char line[200]{};
    std::snprintf(line, sizeof(line), "%s %s #%llu hr=0x%08lX", action,
                  state.identity_name ? state.identity_name : "(unnamed)", state.generation,
                  static_cast<unsigned long>(hr));
    XSX_LOG_INFO("TASK", line);
}

void FinalizeCompletionOnQueue(const std::shared_ptr<AsyncState>& st, HRESULT hr, std::size_t required_size) {
    XTaskQueueHandle queue = nullptr;
    XAsyncCompletionRoutine callback = nullptr;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (st->status != E_PENDING) return;
        callback = st->async ? st->async->callback : nullptr;
        if (callback) {
            queue = st->queue;
            QueueAddRef(queue);
        }
        st->status = hr;
        st->result_size = required_size;
        st->cv.notify_all();
    }
    TraceAsync("complete", *st, hr);
    if (queue) {
        (void)EnqueueToPort(queue, queue->completion_port, XTaskQueuePort::Completion, [st, callback, hr](bool) {
            TraceAsync("callback", *st, hr);
            callback(st->async);
        }, true);
        QueueRelease(queue);
    }
}

void CleanupAsyncState(const std::shared_ptr<AsyncState>& st) {
    if (!st) return;
    XTaskQueueHandle queue = nullptr;
    {
        std::lock_guard lock(st->mutex);
        if (st->cleanup_called) return;
        st->cleanup_called = true;
        queue = st->queue;
        st->queue = nullptr;
    }
    if (st->provider) {
        XAsyncProviderData pd{};
        pd.async = st->async;
        pd.context = st->uses_allocated_context ? st->allocated_context.data() : st->user_context;
        st->provider(XAsyncOp::Cleanup, &pd);
    }
    QueueRelease(queue);
}

} // namespace

TaskQueueEngine& TaskQueueEngine::Instance() {
    static TaskQueueEngine inst;
    return inst;
}

void TaskQueueEngine::Initialize() {
    std::lock_guard<std::mutex> lock(g_engine.mutex);
    g_engine.stopping = false;
    if (!g_engine.initialized) {
        g_engine.initialized = true;
        if (!g_engine.process_default_queue) {
            auto* q = new XTaskQueueObject();
            q->work_port = new XTaskQueuePortObject(XTaskQueueDispatchMode::ThreadPool);
            q->completion_port = new XTaskQueuePortObject(XTaskQueueDispatchMode::ThreadPool);
            g_engine.process_default_queue = q;
        }
    }
}

void TaskQueueEngine::Shutdown() {
    std::vector<std::shared_ptr<AsyncState>> states;
    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        for (auto& kv : g_engine.async_map) {
            states.push_back(kv.second);
        }
        g_engine.async_map.clear();
    }
    for (auto& st : states) {
        CleanupAsyncState(st);
    }

    std::vector<WaiterContext*> waiters;
    {
        std::lock_guard<std::mutex> lock(g_engine.token_mutex);
        waiters.swap(g_engine.waiters);
    }
    for (WaiterContext* w : waiters) {
        DestroyWaiterContext(w);
    }

    bool should_join = false;
    XTaskQueueObject* def_q = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_engine.mutex);
        g_engine.stopping = true;
        g_engine.initialized = false;
        should_join = g_engine.workers_started;
        g_engine.workers_started = false;
        def_q = g_engine.process_default_queue;
        g_engine.process_default_queue = nullptr;
    }

    g_engine.timer_cv.notify_all();

    if (should_join) {
        if (g_engine.timer_worker.joinable()) g_engine.timer_worker.join();
    }
    // Every queued item still runs (with its canceled flag), as the joined workers did before. A shutdown from a
    // task-queue callback (XGameRuntimeUninitialize there) does not wait for its own job (AUD-31, A31-09).
    {
        const std::size_t own = t_in_pool_job ? 1u : 0u;
        std::unique_lock<std::mutex> lock(g_engine.pool_mutex);
        g_engine.pool_idle_cv.wait(lock, [own] { return g_engine.pool_outstanding <= own; });
    }

    if (def_q) {
        QueueRelease(def_q);
    }
}

HRESULT TaskQueueEngine::CreateTaskQueue(XTaskQueueDispatchMode work_mode,
                                         XTaskQueueDispatchMode completion_mode,
                                         XTaskQueueHandle* queue_out) {
    if (!queue_out) return E_POINTER;
    *queue_out = nullptr;
    if (work_mode > XTaskQueueDispatchMode::Immediate || completion_mode > XTaskQueueDispatchMode::Immediate) return E_INVALIDARG;
    auto* q = new XTaskQueueObject();
    q->work_port = new XTaskQueuePortObject(work_mode);
    q->completion_port = new XTaskQueuePortObject(completion_mode);
    *queue_out = q;
    return S_OK;
}

HRESULT TaskQueueEngine::GetPort(XTaskQueueHandle queue, XTaskQueuePort port, XTaskQueuePortHandle* port_out) {
    if (!queue || !port_out) return E_INVALIDARG;
    *port_out = (port == XTaskQueuePort::Work) ? queue->work_port : queue->completion_port;
    return *port_out ? S_OK : E_INVALIDARG;
}

HRESULT TaskQueueEngine::CreateCompositeTaskQueue(XTaskQueuePortHandle work_port,
                                                  XTaskQueuePortHandle completion_port,
                                                  XTaskQueueHandle* queue_out) {
    if (!work_port || !completion_port || !queue_out) return E_INVALIDARG;
    PortAddRef(work_port);
    PortAddRef(completion_port);
    auto* q = new XTaskQueueObject();
    q->work_port = work_port;
    q->completion_port = completion_port;
    *queue_out = q;
    return S_OK;
}

HRESULT TaskQueueEngine::DuplicateHandle(XTaskQueueHandle queue, XTaskQueueHandle* dup_out) {
    if (!queue || !dup_out) return E_INVALIDARG;
    QueueAddRef(queue);
    *dup_out = queue;
    return S_OK;
}

void TaskQueueEngine::CloseTaskQueue(XTaskQueueHandle queue) {
    QueueRelease(queue);
}

bool TaskQueueEngine::Dispatch(XTaskQueueHandle queue, XTaskQueuePort port_kind, std::uint32_t timeout_ms) {
    XTaskQueueObject* q = ResolveQueueOrDefault(queue);
    XTaskQueuePortObject* port = (port_kind == XTaskQueuePort::Work) ? q->work_port : q->completion_port;

    XTaskQueuePortObject::Item item;
    bool found = false;
    {
        std::unique_lock<std::mutex> lock(port->mutex);
        if (port->queue.empty() && timeout_ms > 0) {
            port->cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [port] {
                return !port->queue.empty() || port->terminating;
            });
        }
        if (!port->queue.empty()) {
            item = std::move(port->queue.front());
            port->queue.pop_front();
            found = true;
        }
    }

    if (found && item.fn) {
        bool canceled = item.canceled;
        {
            std::lock_guard<std::mutex> lock(port->mutex);
            canceled = canceled || port->terminating || port->terminated;
        }
        XTaskQueuePortObject* const outer = g_executing_port;
        g_executing_port = port;
        item.fn(canceled);
        g_executing_port = outer;
    }
    QueueRelease(q);
    return found;
}

HRESULT TaskQueueEngine::SubmitCallback(XTaskQueueHandle queue,
                                        XTaskQueuePort port_kind,
                                        void* context,
                                        XTaskQueueCallback callback) {
    return SubmitDelayedCallback(queue, port_kind, 0, context, callback);
}

HRESULT TaskQueueEngine::SubmitDelayedCallback(XTaskQueueHandle queue,
                                               XTaskQueuePort port_kind,
                                               std::uint32_t delay_ms,
                                               void* context,
                                               XTaskQueueCallback callback) {
    if (!callback) return E_INVALIDARG;
    XTaskQueueObject* q = ResolveQueueOrDefault(queue);
    XTaskQueuePortObject* port = (port_kind == XTaskQueuePort::Work) ? q->work_port : q->completion_port;
    auto fn = [context, callback](bool canceled) {
        callback(context, canceled);
    };

    if (delay_ms == 0) {
        const HRESULT hr = EnqueueToPort(q, port, port_kind, std::move(fn));
        QueueRelease(q);
        return hr;
    }
    {
        std::lock_guard<std::mutex> lock(port->mutex);
        if (port->terminating || port->terminated) {
            QueueRelease(q);
            return E_ABORT; // AUD-31 (A31-04)
        }
    }

    EnsureWorkersStarted();
    PortAddRef(port);
    {
        std::lock_guard<std::mutex> lock(g_engine.timer_mutex);
        g_engine.timers.push_back(DelayedWork{
            std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms),
            port,
            std::move(fn),
        });
    }
    g_engine.timer_cv.notify_one();
    QueueRelease(q);
    return S_OK;
}

namespace {

// AUD-31 (A31-03/05): marks a port terminating. Its queued items stay where they are and run on the port's own
// dispatch (thread pool, or XTaskQueueDispatch for a manual port) with canceled set; its delayed items and waiters are
// moved onto it, canceled, as the GDK's CancelPendingEntries appends them.
void BeginPortTermination(XTaskQueueObject* queue, XTaskQueuePortObject* port, XTaskQueuePort port_kind) {
    {
        std::lock_guard<std::mutex> lock(port->mutex);
        if (port->terminating) return; // a port shared by composite queues terminates once
        port->terminating = true;
        port->cv.notify_all();
    }
    std::vector<DelayedWork> due;
    {
        std::lock_guard<std::mutex> lock(g_engine.timer_mutex);
        auto it = std::stable_partition(g_engine.timers.begin(), g_engine.timers.end(),
                                        [port](const DelayedWork& w) { return w.port != port; });
        std::move(it, g_engine.timers.end(), std::back_inserter(due));
        g_engine.timers.erase(it, g_engine.timers.end());
    }
    for (auto& w : due) {
        (void)EnqueueToPort(queue, port, port_kind, std::move(w.fn), true);
        PortRelease(w.port);
    }
    std::vector<std::pair<XTaskQueueCallback, void*>> waiters;
    {
        std::lock_guard<std::mutex> lock(g_engine.token_mutex);
        for (auto* w : g_engine.waiters) {
            bool expected = true;
            if (w->port == port && w->active.compare_exchange_strong(expected, false))
                waiters.emplace_back(w->callback, w->context);
        }
    }
    for (const auto& [cb, ctx] : waiters)
        (void)EnqueueToPort(queue, port, port_kind, [cb = cb, ctx = ctx](bool canceled) { cb(ctx, canceled); }, true);
}

void FinishQueueTermination(XTaskQueueObject* queue, void* context, XTaskQueueTerminatedCallback callback) {
    {
        std::lock_guard<std::mutex> lock(queue->completion_port->mutex);
        queue->completion_port->terminated = true;
    }
    if (callback) callback(context);
    {
        std::lock_guard<std::mutex> lock(queue->term_mutex);
        queue->terminated = true;
    }
    queue->term_cv.notify_all();
    QueueRelease(queue);
}

} // namespace

HRESULT TaskQueueEngine::Terminate(XTaskQueueHandle queue,
                                   bool wait,
                                   void* callback_context,
                                   XTaskQueueTerminatedCallback callback) {
    if (!queue) return E_INVALIDARG;
    bool first = false;
    {
        std::lock_guard<std::mutex> lock(queue->term_mutex);
        if (!queue->terminating) {
            queue->terminating = true;
            first = true;
        } else if (!wait) {
            return S_OK; // a second Terminate of the same queue only waits like the first
        }
    }
    if (first) {
        QueueAddRef(queue); // released by FinishQueueTermination
        BeginPortTermination(queue, queue->work_port, XTaskQueuePort::Work);
        BeginPortTermination(queue, queue->completion_port, XTaskQueuePort::Completion);
        // The work port's termination entry runs behind its pending items; it then puts the completion port's entry
        // behind that port's items, and the title's callback runs there (GDK: OnTerminationCallback, Work then
        // Completion level). Entries run on the ports' own dispatch: a manual port needs XTaskQueueDispatch for them.
        auto completion_entry = [queue, callback_context, callback](bool) {
            FinishQueueTermination(queue, callback_context, callback);
        };
        auto work_entry = [queue, completion_entry](bool) mutable {
            {
                std::lock_guard<std::mutex> lock(queue->work_port->mutex);
                queue->work_port->terminated = true;
            }
            if (FAILED(EnqueueToPort(queue, queue->completion_port, XTaskQueuePort::Completion, std::move(completion_entry), true)))
                FinishQueueTermination(queue, nullptr, nullptr);
        };
        if (FAILED(EnqueueToPort(queue, queue->work_port, XTaskQueuePort::Work, std::move(work_entry), true))) {
            XSX_LOG_ERROR("xgameruntime.dll", "XTaskQueueTerminate could not queue its termination entry (out of memory)");
            return E_OUTOFMEMORY;
        }
    }
    if (wait) {
        if (g_executing_port == queue->work_port || g_executing_port == queue->completion_port) {
            // The termination entries run behind this callback; the console's TaskQueue waits here for ever as well.
            XSX_LOG_ERROR("xgameruntime.dll", "XTaskQueueTerminate(wait) from a callback of the same queue waits for its own "
                                              "termination, which runs only after this callback (as on the console)");
        }
        std::unique_lock<std::mutex> lock(queue->term_mutex);
        queue->term_cv.wait(lock, [queue] { return queue->terminated; });
    }
    return S_OK;
}

HRESULT TaskQueueEngine::RegisterWaiter(XTaskQueueHandle queue,
                                        XTaskQueuePort port_kind,
                                        HANDLE wait_handle,
                                        void* context,
                                        XTaskQueueCallback callback,
                                        XTaskQueueRegistrationToken* token_out) {
    if (!queue || !wait_handle || !callback || !token_out) return E_INVALIDARG;
    XTaskQueuePortObject* port = (port_kind == XTaskQueuePort::Work) ? queue->work_port : queue->completion_port;
    auto* ctx = new WaiterContext();
    ctx->wait_handle = wait_handle;
    ctx->queue = queue;
    ctx->port = port;
    ctx->port_kind = port_kind;
    ctx->context = context;
    ctx->callback = callback;
    QueueAddRef(queue);
    PortAddRef(port);

    if (!RegisterWaitForSingleObject(&ctx->wait_object, wait_handle, &WaiterOsCallback, ctx,
                                     INFINITE, WT_EXECUTEINWAITTHREAD | WT_EXECUTEONLYONCE)) {
        const DWORD err = GetLastError();
        PortRelease(port);
        QueueRelease(queue);
        delete ctx;
        return HRESULT_FROM_WIN32(err);
    }

    std::lock_guard<std::mutex> lock(g_engine.token_mutex);
    const std::uint64_t tok = g_engine.next_token++;
    ctx->token = tok;
    g_engine.waiters.push_back(ctx);
    token_out->token = tok;
    return S_OK;
}

void TaskQueueEngine::UnregisterWaiter(XTaskQueueHandle /*queue*/, XTaskQueueRegistrationToken token) {
    WaiterContext* removed = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_engine.token_mutex);
        for (auto it = g_engine.waiters.begin(); it != g_engine.waiters.end(); ++it) {
            if ((*it)->token == token.token) {
                removed = *it;
                removed->active.store(false, std::memory_order_release);
                g_engine.waiters.erase(it);
                break;
            }
        }
    }
    if (removed) {
        DestroyWaiterContext(removed);
    }
}

HRESULT TaskQueueEngine::RegisterMonitor(XTaskQueueHandle queue,
                                         void* context,
                                         XTaskQueueMonitorCallback callback,
                                         XTaskQueueRegistrationToken* token_out) {
    if (!queue || !callback || !token_out) return E_INVALIDARG;
    std::uint64_t tok = 0;
    {
        std::lock_guard<std::mutex> lock(g_engine.token_mutex);
        tok = g_engine.next_token++;
    }
    auto add_mon = [&](XTaskQueuePortObject* p, XTaskQueuePort kind) {
        std::lock_guard<std::mutex> lock(p->mutex);
        p->monitors.push_back(XTaskQueuePortObject::Monitor{tok, context, callback, queue, kind});
    };
    add_mon(queue->work_port, XTaskQueuePort::Work);
    add_mon(queue->completion_port, XTaskQueuePort::Completion);
    token_out->token = tok;
    return S_OK;
}

void TaskQueueEngine::UnregisterMonitor(XTaskQueueHandle queue, XTaskQueueRegistrationToken token) {
    if (!queue) return;
    auto rem_mon = [&](XTaskQueuePortObject* p) {
        std::lock_guard<std::mutex> lock(p->mutex);
        auto it = std::remove_if(p->monitors.begin(), p->monitors.end(), [&](const XTaskQueuePortObject::Monitor& m) {
            return m.token == token.token;
        });
        p->monitors.erase(it, p->monitors.end());
    };
    rem_mon(queue->work_port);
    rem_mon(queue->completion_port);
}

bool TaskQueueEngine::GetCurrentProcessTaskQueue(XTaskQueueHandle* queue_out) {
    if (!queue_out) return false;
    *queue_out = ResolveQueueOrDefault(nullptr);
    return *queue_out != nullptr;
}

void TaskQueueEngine::SetCurrentProcessTaskQueue(XTaskQueueHandle queue) {
    XTaskQueueObject* old = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_engine.mutex);
        old = g_engine.process_default_queue;
        if (queue) {
            QueueAddRef(queue);
        }
        g_engine.process_default_queue = queue;
    }
    if (old) QueueRelease(old);
}

HRESULT TaskQueueEngine::AsyncBegin(XAsyncBlock* async,
                                    void* context,
                                    const void* identity,
                                    const char* identity_name,
                                    XAsyncProvider provider) {
    if (!async || !provider) return E_INVALIDARG;

    auto st = std::make_shared<AsyncState>();
    st->async = async;
    st->identity = identity;
    st->identity_name = identity_name;
    st->provider = provider;
    st->queue = ResolveQueueOrDefault(async->queue);
    st->user_context = context;

    std::shared_ptr<AsyncState> prev;
    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end()) {
            prev = it->second;
        }
        st->generation = g_engine.next_generation++;
        g_engine.async_map[async] = st;
    }
    if (prev) {
        CleanupAsyncState(prev);
    }

    AsyncBlockInternal bi{};
    bi.magic = kAsyncMagic;
    bi.generation = st->generation;
    bi.state_ptr = st.get();
    std::memcpy(async->internal, &bi, sizeof(bi));

    XAsyncProviderData pdata{};
    pdata.async = async;
    pdata.context = context;
    TraceAsync("begin", *st, E_PENDING);
    const HRESULT hr = provider(XAsyncOp::Begin, &pdata);
    if (FAILED(hr)) {
        {
            std::lock_guard<std::mutex> lock(g_engine.async_mutex);
            auto it = g_engine.async_map.find(async);
            if (it != g_engine.async_map.end() && it->second == st) {
                g_engine.async_map.erase(it);
            }
        }
        CleanupAsyncState(st);
    }
    return hr;
}

HRESULT TaskQueueEngine::AsyncBeginAlloc(XAsyncBlock* async,
                                         void* context,
                                         const void* identity,
                                         const char* identity_name,
                                         XAsyncProvider provider,
                                         std::size_t context_size) {
    if (!async || !provider) return E_INVALIDARG;

    auto st = std::make_shared<AsyncState>();
    st->async = async;
    st->identity = identity;
    st->identity_name = identity_name;
    st->provider = provider;
    st->queue = ResolveQueueOrDefault(async->queue);
    st->uses_allocated_context = true;
    st->allocated_context.resize(context_size);
    if (context && context_size > 0) {
        std::memcpy(st->allocated_context.data(), context, context_size);
    }
    st->user_context = st->allocated_context.data();

    std::shared_ptr<AsyncState> prev;
    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end()) {
            prev = it->second;
        }
        st->generation = g_engine.next_generation++;
        g_engine.async_map[async] = st;
    }
    if (prev) {
        CleanupAsyncState(prev);
    }

    AsyncBlockInternal bi{};
    bi.magic = kAsyncMagic;
    bi.generation = st->generation;
    bi.state_ptr = st.get();
    std::memcpy(async->internal, &bi, sizeof(bi));

    XAsyncProviderData pdata{};
    pdata.async = async;
    pdata.context = st->user_context;
    TraceAsync("begin", *st, E_PENDING);
    const HRESULT hr = provider(XAsyncOp::Begin, &pdata);
    if (FAILED(hr)) {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end() && it->second == st) {
            g_engine.async_map.erase(it);
        }
        CleanupAsyncState(st);
    }
    return hr;
}

HRESULT TaskQueueEngine::AsyncSchedule(XAsyncBlock* async, std::uint32_t delay_ms) {
    auto st = LookupAsyncState(async);
    if (!st || !st->provider) return E_INVALIDARG;

    XTaskQueueHandle queue;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (st->scheduled || st->status != E_PENDING) return E_UNEXPECTED;
        queue = st->queue;
        if (!queue) return E_UNEXPECTED;
        QueueAddRef(queue);
        st->scheduled = true;
    }

    auto work_fn = [st](bool canceled) {
        {
            std::lock_guard lock(st->mutex);
            st->scheduled = false; // DoWork may request the next iteration.
            if (st->status != E_PENDING) return;
        }
        if (canceled || st->cancelled) {
            XAsyncProviderData pd{};
            pd.async = st->async;
            pd.context = st->user_context;
            st->provider(XAsyncOp::Cancel, &pd);
            FinalizeCompletionOnQueue(st, E_ABORT, 0);
            return;
        }
        XAsyncProviderData pd{};
        pd.async = st->async;
        pd.context = st->user_context;
        const HRESULT hr = st->provider(XAsyncOp::DoWork, &pd);
        if (hr != E_PENDING) {
            // Provider completed directly without separate XAsyncComplete call or failed.
            bool need_finalize = false;
            {
                std::lock_guard<std::mutex> lock(st->mutex);
                if (st->status == E_PENDING) {
                    need_finalize = true;
                }
            }
            if (need_finalize) {
                FinalizeCompletionOnQueue(st, hr, 0);
            }
        }
    };

    if (delay_ms == 0) {
        // AUD-31 (A31-04): a terminated queue refuses the schedule (E_ABORT), as XAsyncSchedule does on the console.
        const HRESULT hr = EnqueueToPort(queue, queue->work_port, XTaskQueuePort::Work, std::move(work_fn));
        if (FAILED(hr)) {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->scheduled = false;
        }
        QueueRelease(queue);
        return hr;
    }
    {
        std::lock_guard<std::mutex> lock(queue->work_port->mutex);
        if (queue->work_port->terminating || queue->work_port->terminated) {
            {
                std::lock_guard<std::mutex> slock(st->mutex);
                st->scheduled = false;
            }
            QueueRelease(queue);
            return E_ABORT;
        }
    }

    EnsureWorkersStarted();
    PortAddRef(queue->work_port);
    {
        std::lock_guard<std::mutex> lock(g_engine.timer_mutex);
        g_engine.timers.push_back(DelayedWork{
            std::chrono::steady_clock::now() + std::chrono::milliseconds(delay_ms),
            queue->work_port,
            std::move(work_fn),
        });
    }
    g_engine.timer_cv.notify_one();
    QueueRelease(queue);
    return S_OK;
}

void TaskQueueEngine::AsyncComplete(XAsyncBlock* async, HRESULT result, std::size_t required_buffer_size) {
    auto st = LookupAsyncState(async);
    if (!st) return;
    FinalizeCompletionOnQueue(st, result, required_buffer_size);
}

HRESULT TaskQueueEngine::AsyncRun(XAsyncBlock* async, XAsyncWork work) {
    if (!async || !work) return E_INVALIDARG;

    auto st = std::make_shared<AsyncState>();
    st->async = async;
    st->identity = reinterpret_cast<const void*>(work);
    st->identity_name = "XAsyncRun";
    st->queue = ResolveQueueOrDefault(async->queue);

    std::shared_ptr<AsyncState> prev;
    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end()) prev = it->second;
        st->generation = g_engine.next_generation++;
        g_engine.async_map[async] = st;
    }
    if (prev) CleanupAsyncState(prev);

    AsyncBlockInternal bi{};
    bi.magic = kAsyncMagic;
    bi.generation = st->generation;
    bi.state_ptr = st.get();
    std::memcpy(async->internal, &bi, sizeof(bi));

    const HRESULT queued = EnqueueToPort(st->queue, st->queue->work_port, XTaskQueuePort::Work, [st, work](bool canceled) {
        const HRESULT hr = canceled ? E_ABORT : work(st->async);
        FinalizeCompletionOnQueue(st, hr, 0);
    });
    if (FAILED(queued)) {
        // AUD-31 (A31-04): a terminated queue refuses the call (E_ABORT); the block is not started, no callback comes.
        {
            std::lock_guard<std::mutex> lock(g_engine.async_mutex);
            auto it = g_engine.async_map.find(async);
            if (it != g_engine.async_map.end() && it->second == st) g_engine.async_map.erase(it);
        }
        std::memset(async->internal, 0, sizeof(async->internal));
        return queued;
    }
    return S_OK;
}

HRESULT TaskQueueEngine::AsyncGetStatus(XAsyncBlock* async, bool wait) {
    auto st = LookupAsyncState(async);
    if (!st) return E_INVALIDARG;
    std::unique_lock<std::mutex> lock(st->mutex);
    if (wait && st->status == E_PENDING) {
        st->cv.wait(lock, [&] { return st->status != E_PENDING; });
    }
    return st->status;
}

HRESULT TaskQueueEngine::AsyncGetResultSize(XAsyncBlock* async, std::size_t* buffer_size_out) {
    if (!buffer_size_out) return E_POINTER;
    auto st = LookupAsyncState(async);
    if (!st) return E_INVALIDARG;
    std::lock_guard<std::mutex> lock(st->mutex);
    if (st->status == E_PENDING) return E_PENDING;
    *buffer_size_out = st->result_size;
    return st->status;
}

HRESULT TaskQueueEngine::AsyncGetResult(XAsyncBlock* async,
                                        const void* identity,
                                        std::size_t buffer_size,
                                        void* buffer,
                                        std::size_t* buffer_used_out) {
    auto st = LookupAsyncState(async);
    if (!st) return E_INVALIDARG;

    HRESULT status_copy = E_PENDING;
    std::size_t req_size = 0;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        status_copy = st->status;
        req_size = st->result_size;
        // Shared status-only result wrappers can finish several operations.
        // A typed result must always belong to the matching provider.
        if ((identity || req_size != 0) && identity != st->identity) return E_INVALIDARG;
    }
    if (status_copy == E_PENDING) return E_PENDING;

    if (req_size > 0 && buffer == nullptr) {
        return E_INVALIDARG;
    }
    if (buffer_size < req_size) {
        return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    }

    TraceAsync("result", *st, status_copy);
    HRESULT final_hr = status_copy;
    if (FAILED(status_copy)) {
        if (buffer_used_out) *buffer_used_out = 0;
    } else if (st->has_payload) {
        if (req_size > 0 && buffer) {
            if (st->copy_payload) st->copy_payload(buffer, st->payload.data(), req_size);
            else std::memcpy(buffer, st->payload.data(), req_size);
        }
        if (buffer_used_out) *buffer_used_out = req_size;
    } else if (st->provider) {
        XAsyncProviderData pd{};
        pd.async = async;
        pd.bufferSize = buffer_size;
        pd.buffer = buffer;
        pd.context = st->user_context;
        final_hr = st->provider(XAsyncOp::GetResult, &pd);
        if (buffer_used_out) *buffer_used_out = req_size;
    } else {
        if (buffer_used_out) *buffer_used_out = 0;
    }

    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end() && it->second == st) {
            g_engine.async_map.erase(it);
        }
    }
    CleanupAsyncState(st);
    return final_hr;
}

void TaskQueueEngine::AsyncCancel(XAsyncBlock* async) {
    auto st = LookupAsyncState(async);
    if (!st) return;
    {
        std::lock_guard<std::mutex> lock(st->mutex);
        st->cancelled = true;
    }
    if (st->provider) {
        XAsyncProviderData pd{};
        pd.async = async;
        pd.context = st->user_context;
        st->provider(XAsyncOp::Cancel, &pd);
    }
    FinalizeCompletionOnQueue(st, E_ABORT, 0);
}

HRESULT TaskQueueEngine::CompleteWithPayload(XAsyncBlock* async,
                                             const void* identity,
                                             const char* identity_name,
                                             HRESULT result,
                                             const void* payload,
                                             std::size_t payload_size) {
    if (!async) return E_INVALIDARG;
    auto st = std::make_shared<AsyncState>();
    st->async = async;
    st->identity = identity;
    st->identity_name = identity_name;
    st->queue = ResolveQueueOrDefault(async->queue);
    st->has_payload = true;
    st->result_size = payload_size;
    if (payload && payload_size > 0) {
        st->payload.resize(payload_size);
        std::memcpy(st->payload.data(), payload, payload_size);
    }

    std::shared_ptr<AsyncState> prev;
    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end()) prev = it->second;
        st->generation = g_engine.next_generation++;
        g_engine.async_map[async] = st;
    }
    if (prev) CleanupAsyncState(prev);

    AsyncBlockInternal bi{};
    bi.magic = kAsyncMagic;
    bi.generation = st->generation;
    bi.state_ptr = st.get();
    std::memcpy(async->internal, &bi, sizeof(bi));

    FinalizeCompletionOnQueue(st, result, payload_size);
    return S_OK;
}

HRESULT TaskQueueEngine::CompleteWithFn(XAsyncBlock* async,
                                        const void* identity,
                                        const char* identity_name,
                                        std::function<HRESULT(std::vector<std::uint8_t>& out_buf)> fn,
                                        CopyPayload copy_payload) {
    if (!fn) return E_INVALIDARG;
    return StartWork(async, identity, identity_name,
        [fn = std::move(fn)](auto& out, const auto&) { return fn(out); }, false, copy_payload);
}

HRESULT TaskQueueEngine::RunDialog(XAsyncBlock* async, const void* identity, const char* name,
                                   HRESULT (*dialog)(const std::atomic<bool>&)) {
    return StartWork(async, identity, name, [dialog](auto&, const auto& cancel) { return dialog(cancel); }, true);
}

HRESULT TaskQueueEngine::StartWork(XAsyncBlock* async, const void* identity, const char* identity_name,
                                   AsyncWorkFn fn, bool separate_thread, CopyPayload copy_payload) {
    if (!async) return E_INVALIDARG;
    auto st = std::make_shared<AsyncState>();
    st->async = async;
    st->identity = identity;
    st->identity_name = identity_name;
    st->queue = ResolveQueueOrDefault(async->queue);
    st->has_payload = true;

    st->copy_payload = copy_payload;

    std::shared_ptr<AsyncState> prev;
    {
        std::lock_guard<std::mutex> lock(g_engine.async_mutex);
        auto it = g_engine.async_map.find(async);
        if (it != g_engine.async_map.end()) prev = it->second;
        st->generation = g_engine.next_generation++;
        g_engine.async_map[async] = st;
    }
    if (prev) CleanupAsyncState(prev);

    AsyncBlockInternal bi{};
    bi.magic = kAsyncMagic;
    bi.generation = st->generation;
    bi.state_ptr = st.get();
    std::memcpy(async->internal, &bi, sizeof(bi));

    auto run = [st, fn = std::move(fn)](bool canceled) {
        if (canceled || st->cancelled) {
            FinalizeCompletionOnQueue(st, E_ABORT, 0);
            return;
        }
        std::vector<std::uint8_t> out;
        const HRESULT hr = fn(out, st->cancelled);
        const std::size_t sz = SUCCEEDED(hr) ? out.size() : 0;
        {
            std::lock_guard<std::mutex> lock(st->mutex);
            st->payload = std::move(out);
        }
        FinalizeCompletionOnQueue(st, hr, sz);
    };
    if (!separate_thread) {
        // The provider already reported the call as started; a terminated queue completes it with E_ABORT.
        if (FAILED(EnqueueToPort(st->queue, st->queue->work_port, XTaskQueuePort::Work, std::move(run))))
            FinalizeCompletionOnQueue(st, E_ABORT, 0);
    } else {
        using Work = decltype(run);
        auto* work = new Work(std::move(run));
        if (!TrySubmitThreadpoolCallback([](PTP_CALLBACK_INSTANCE instance, void* context) {
            std::unique_ptr<Work> owned(static_cast<Work*>(context));
            CallbackMayRunLong(instance);
            (*owned)(false);
        }, work, nullptr)) {
            const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
            delete work;
            FinalizeCompletionOnQueue(st, hr, 0);
        }
    }
    return S_OK;
}

} // namespace xsx::xgr
