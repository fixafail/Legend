#pragma once

#include "shims/xgameruntime/xgr_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <vector>

namespace xsx::xgr {

class TaskQueueEngine {
public:
    static TaskQueueEngine& Instance();

    void Initialize();
    void Shutdown();

    HRESULT CreateTaskQueue(XTaskQueueDispatchMode work_mode,
                            XTaskQueueDispatchMode completion_mode,
                            XTaskQueueHandle* queue_out);
    HRESULT GetPort(XTaskQueueHandle queue, XTaskQueuePort port, XTaskQueuePortHandle* port_out);
    HRESULT CreateCompositeTaskQueue(XTaskQueuePortHandle work_port,
                                     XTaskQueuePortHandle completion_port,
                                     XTaskQueueHandle* queue_out);
    HRESULT DuplicateHandle(XTaskQueueHandle queue, XTaskQueueHandle* dup_out);
    void CloseTaskQueue(XTaskQueueHandle queue);

    bool Dispatch(XTaskQueueHandle queue, XTaskQueuePort port, std::uint32_t timeout_ms);
    HRESULT SubmitCallback(XTaskQueueHandle queue,
                           XTaskQueuePort port,
                           void* context,
                           XTaskQueueCallback callback);
    HRESULT SubmitDelayedCallback(XTaskQueueHandle queue,
                                  XTaskQueuePort port,
                                  std::uint32_t delay_ms,
                                  void* context,
                                  XTaskQueueCallback callback);
    HRESULT Terminate(XTaskQueueHandle queue,
                      bool wait,
                      void* callback_context,
                      XTaskQueueTerminatedCallback callback);
    HRESULT RegisterWaiter(XTaskQueueHandle queue,
                           XTaskQueuePort port,
                           HANDLE wait_handle,
                           void* context,
                           XTaskQueueCallback callback,
                           XTaskQueueRegistrationToken* token_out);
    void UnregisterWaiter(XTaskQueueHandle queue, XTaskQueueRegistrationToken token);
    HRESULT RegisterMonitor(XTaskQueueHandle queue,
                            void* context,
                            XTaskQueueMonitorCallback callback,
                            XTaskQueueRegistrationToken* token_out);
    void UnregisterMonitor(XTaskQueueHandle queue, XTaskQueueRegistrationToken token);

    bool GetCurrentProcessTaskQueue(XTaskQueueHandle* queue_out);
    void SetCurrentProcessTaskQueue(XTaskQueueHandle queue);

    // XAsync APIs
    HRESULT AsyncBegin(XAsyncBlock* async,
                       void* context,
                       const void* identity,
                       const char* identity_name,
                       XAsyncProvider provider);
    HRESULT AsyncBeginAlloc(XAsyncBlock* async,
                            void* context,
                            const void* identity,
                            const char* identity_name,
                            XAsyncProvider provider,
                            std::size_t context_size);
    HRESULT AsyncSchedule(XAsyncBlock* async, std::uint32_t delay_ms);
    void AsyncComplete(XAsyncBlock* async, HRESULT result, std::size_t required_buffer_size);
    HRESULT AsyncRun(XAsyncBlock* async, XAsyncWork work);
    HRESULT AsyncGetStatus(XAsyncBlock* async, bool wait);
    HRESULT AsyncGetResultSize(XAsyncBlock* async, std::size_t* buffer_size_out);
    HRESULT AsyncGetResult(XAsyncBlock* async,
                           const void* identity,
                           std::size_t buffer_size,
                           void* buffer,
                           std::size_t* buffer_used_out);
    void AsyncCancel(XAsyncBlock* async);

    // Sandbox helper for immediate/queued local completions with payload copy
    HRESULT CompleteWithPayload(XAsyncBlock* async,
                                const void* identity,
                                const char* identity_name,
                                HRESULT result,
                                const void* payload,
                                std::size_t payload_size);

    using CopyPayload = void (*)(void* destination, const void* source, std::size_t size);
    HRESULT CompleteWithFn(XAsyncBlock* async,
                           const void* identity,
                           const char* identity_name,
                           std::function<HRESULT(std::vector<std::uint8_t>& out_buf)> fn,
                           CopyPayload copy_payload = nullptr);

    // Native modal UI needs its own message pump even on a manual or immediate game queue.
    HRESULT RunDialog(XAsyncBlock* async, const void* identity, const char* name,
                      HRESULT (*dialog)(const std::atomic<bool>&));

private:
    using AsyncWorkFn = std::function<HRESULT(std::vector<std::uint8_t>&, const std::atomic<bool>&)>;
    HRESULT StartWork(XAsyncBlock* async, const void* identity, const char* name, AsyncWorkFn work,
                      bool separate_thread, CopyPayload copy_payload = nullptr);
    TaskQueueEngine() = default;
    ~TaskQueueEngine() = default;
    TaskQueueEngine(const TaskQueueEngine&) = delete;
    TaskQueueEngine& operator=(const TaskQueueEngine&) = delete;
};

} // namespace xsx::xgr
