#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>

#include "shims/xgameruntime/xgr_types.h"
#include "common/logger.h"

#include <atomic>
#include <thread>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
void* WINAPI XMemAllocDefault(std::size_t size, std::uint64_t attributes);
void WINAPI XMemFreeDefault(void* address, std::uint64_t attributes);

HRESULT __cdecl HCInitialize(void* args);
void __cdecl HCCleanup();
HRESULT __cdecl HCHttpCallCreate(void** call_out);
HRESULT __cdecl HCHttpCallCloseHandle(void* call);
HRESULT __cdecl HCHttpCallRequestSetUrl(void* call, const char* method, const char* url);
HRESULT __cdecl HCHttpCallPerformAsync(void* call, xsx::xgr::XAsyncBlock* async);
HRESULT __cdecl HCHttpCallResponseGetStatusCode(void* call, std::uint32_t* code_out);
HRESULT __cdecl HCHttpCallResponseGetNetworkErrorCode(void* call, HRESULT* err_out, std::uint32_t* plat_out);
}

namespace {

constexpr GUID MakeGuid(std::uint32_t d1, std::uint16_t d2, std::uint16_t d3,
                        std::uint8_t b0, std::uint8_t b1, std::uint8_t b2, std::uint8_t b3,
                        std::uint8_t b4, std::uint8_t b5, std::uint8_t b6, std::uint8_t b7) {
    return GUID{d1, d2, d3, {b0, b1, b2, b3, b4, b5, b6, b7}};
}

std::filesystem::path GetBinDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, n)).parent_path();
}

template <typename Fn>
Fn Slot(void* obj, std::size_t byte_offset) {
    auto** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byte_offset / sizeof(void*)]);
}

std::atomic<int> g_manual_callbacks{0};
void CALLBACK OnAsyncComplete(xsx::xgr::XAsyncBlock* async) {
    if (async && async->context) {
        auto* flag = static_cast<std::atomic<int>*>(async->context);
        flag->fetch_add(1, std::memory_order_acq_rel);
    }
    g_manual_callbacks.fetch_add(1, std::memory_order_acq_rel);
}

bool Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        return false;
    }
    return true;
}

} // namespace

int main() {
    xsx::SetLogConsoleEnabled(false);
    const auto bin_dir = GetBinDir();
    const auto test_saves = bin_dir / L"test_saves_xgr";
    std::error_code ec;
    std::filesystem::remove_all(test_saves, ec);
    SetEnvironmentVariableW(L"XSX_SAVE_ROOT", test_saves.c_str());

    // Anchor xmem.dll in IAT so xgameruntime.dll is preloaded before LOAD_LIBRARY_SEARCH_SYSTEM32
    void* anchor_mem = XMemAllocDefault(64, 0);
    if (!Check(anchor_mem != nullptr, "XMemAllocDefault preload anchor failed")) return 1;
    XMemFreeDefault(anchor_mem, 0);

    // 1. Test LOAD_LIBRARY_SEARCH_SYSTEM32 returns OUR build/bin/xgameruntime.dll!
    HMODULE h_xgr = LoadLibraryExW(L"xgameruntime.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!Check(h_xgr != nullptr, "LoadLibraryExW(xgameruntime.dll, 0x800) failed")) return 1;
    wchar_t mod_path[MAX_PATH]{};
    GetModuleFileNameW(h_xgr, mod_path, MAX_PATH);
    const std::filesystem::path loaded_path(mod_path);
    if (!Check(loaded_path.parent_path() == bin_dir, "LOAD_LIBRARY_SEARCH_SYSTEM32 loaded System32 instead of sandbox xgameruntime.dll")) {
        std::fprintf(stderr, "  loaded: %ls\n  expected dir: %ls\n", mod_path, bin_dir.c_str());
        return 1;
    }
    std::printf("[PASS] LOAD_LIBRARY_SEARCH_SYSTEM32 resolved sandbox xgameruntime.dll\n");

    using InitEx2Fn = HRESULT(WINAPI*)(std::uint64_t, std::uint64_t, std::uint64_t, void*);
    using UninitFn  = void(WINAPI*)();
    using QueryFn   = HRESULT(WINAPI*)(const GUID*, REFIID, void**);
    auto pInitEx2 = reinterpret_cast<InitEx2Fn>(GetProcAddress(h_xgr, "InitializeApiImplEx2"));
    auto pUninit  = reinterpret_cast<UninitFn>(GetProcAddress(h_xgr, "UninitializeApiImpl"));
    auto pQuery   = reinterpret_cast<QueryFn>(GetProcAddress(h_xgr, "QueryApiImpl"));
    if (!Check(pInitEx2 && pUninit && pQuery, "Missing InitializeApiImplEx2/UninitializeApiImpl/QueryApiImpl")) return 1;

    // 2. InitializeApiImplEx2 with exact tokens from game_scarlett_master.exe
    if (!Check(SUCCEEDED(pInitEx2(0x633600002712ULL, 0x65F400001EDDULL, 2, nullptr)), "InitializeApiImplEx2 failed")) return 1;

    // Query all 20 known Provider GUIDs used by game_scarlett_master.exe + companion DLLs
    constexpr GUID kAllProviders[] = {
        MakeGuid(0x073B7DCB,0x1FCF,0x4030,0x94,0xBE,0xE3,0xC9,0xEB,0x62,0x34,0x28), // Async/TaskQueue
        MakeGuid(0x01ACD177,0x91F9,0x4763,0xA3,0x8E,0xCC,0xBB,0x55,0xCE,0x32,0xE0), // XUser
        MakeGuid(0x0DD112AC,0x7C24,0x448C,0xB9,0x2B,0x39,0x60,0xFB,0x5B,0xD3,0x0C), // XStore
        MakeGuid(0x704C3F58,0xE629,0x4CC2,0xB1,0x97,0x30,0x51,0x1B,0x99,0x6F,0xE2), // XGameSave
        MakeGuid(0xAF406016,0xE850,0x4AA8,0xA8,0x8D,0x2F,0x3D,0xCB,0x9D,0xAC,0x7E), // XPackage
        MakeGuid(0xE349BD1A,0xFC20,0x4E40,0xB9,0x9C,0x41,0x78,0xCC,0x6B,0x40,0x9F), // XSystem
        MakeGuid(0xB884675D,0xB738,0x4A9C,0x81,0x5D,0x9A,0x9A,0x1E,0x0C,0x6C,0x9B), // XAnalytics
        MakeGuid(0x973A344E,0x24BF,0x4D0F,0x84,0x57,0x56,0xC5,0x34,0x89,0x2B,0x29), // XGameTitle
        MakeGuid(0x8836FE87,0xEDB9,0x4FE3,0x8D,0xAD,0x05,0xF0,0xD2,0xCD,0x5B,0x40), // XThread
        MakeGuid(0x8CA467F7,0x22E8,0x4096,0x84,0x56,0xBB,0x8A,0xA1,0x3F,0x79,0xD8), // XError
        MakeGuid(0x37E56907,0x2F10,0x41E8,0xB7,0x2F,0x36,0xED,0xB1,0x85,0x33,0x1A), // XNetworking
        MakeGuid(0xDFCD4649,0x4FF8,0x4043,0xBA,0x07,0x35,0xD6,0x07,0xDF,0x98,0xB0), // XGameUi
        MakeGuid(0x3E241977,0x6237,0x41E9,0x85,0x59,0x10,0x2C,0x2D,0x99,0x83,0xF1), // XAccessibility
        MakeGuid(0x1B339674,0x328D,0x4283,0xA2,0x00,0x31,0x71,0xF1,0x8D,0x36,0x39), // XGameApp
        MakeGuid(0xA4F1AEE2,0x4BF1,0x4485,0xB0,0x08,0xA7,0xC2,0x6D,0x52,0xAC,0x27), // XAppCapture1
        MakeGuid(0x186D5592,0xA72D,0x45FB,0x95,0x60,0x11,0xAE,0xD0,0xE6,0x64,0x7A), // XAppCapture2
        MakeGuid(0x03F0FE74,0xFDD9,0x4E5C,0xB6,0x30,0xF9,0x33,0x9C,0x47,0xAC,0xC5), // XDisplay
        MakeGuid(0xF4FAF4D4,0x2D04,0x4FCE,0xB3,0xE0,0x47,0x4A,0x71,0x3A,0x3E,0x84), // GameEnv
        MakeGuid(0xBBFBDCC7,0xBFE7,0x409B,0xA5,0xCA,0xED,0xF0,0x54,0x96,0x0B,0x4D), // XGameEvent
        MakeGuid(0x0A2192AA,0xB2D5,0x4D58,0x83,0xBE,0x38,0x3B,0x6D,0x80,0x79,0x9E), // XGameStreaming
        MakeGuid(0x0651AAE2,0x4012,0x4077,0xBF,0x84,0x8B,0x90,0x97,0x09,0x0E,0x2C), // XGameInvite
    };
    for (const auto& pg : kAllProviders) {
        void* obj = nullptr;
        if (!Check(SUCCEEDED(pQuery(&pg, pg, &obj)) && obj != nullptr, "QueryApiImpl failed for provider")) return 1;
        Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj); // Release
    }
    std::printf("[PASS] QueryApiImpl succeeded across all %zu providers\n", std::size(kAllProviders));

    // PKT-30 (RA C-06): the XAccessibility provider. Closed captions keep their state, high contrast and speech to text
    // answer, the speech synthesizer speaks through SAPI into a RIFF/WAVE stream. Negative control: a slot no GDK API
    // uses reports E_NOTIMPL instead of S_OK.
    {
        void* acc = nullptr;
        pQuery(&kAllProviders[12], kAllProviders[12], &acc);
        if (!Check(acc != nullptr, "PKT-30 XAccessibility provider")) return 1;
        struct Captions { std::uint8_t colors[12]; std::uint32_t edge, style; float scale; bool enabled; } captions{};
        const auto get_captions = Slot<HRESULT(WINAPI*)(void*, Captions*)>(acc, 0x18);
        bool ok = Check(get_captions(acc, &captions) == S_OK && !captions.enabled && captions.scale == 1.0f,
                        "PKT-30 C-06: closed caption defaults");
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, bool)>(acc, 0x20)(acc, true) == S_OK && get_captions(acc, &captions) == S_OK &&
                        captions.enabled, "PKT-30 C-06: closed captions keep the enabled state");
        Slot<HRESULT(WINAPI*)(void*, bool)>(acc, 0x20)(acc, false);
        std::uint32_t contrast = 99u, hypothesis = 0u;
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, std::uint32_t*)>(acc, 0x28)(acc, &contrast) == S_OK && contrast <= 3u,
                    "PKT-30 C-06: high contrast mode");
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, const char*, const char*, std::uint32_t, std::uint32_t*)>(acc, 0x88)(
                        acc, "Player", "hello", 0u, &hypothesis) == S_OK && hypothesis != 0u &&
                        Slot<HRESULT(WINAPI*)(void*, std::uint32_t, const char*)>(acc, 0x98)(acc, hypothesis, "hello world") == S_OK,
                    "PKT-30 C-06: speech-to-text hypothesis");
        struct Voice { const char *description, *display_name; std::uint32_t gender; const char *voice_id, *language; };
        int voices = 0;
        using VoiceCallback = bool(CALLBACK*)(const Voice*, void*);
        const VoiceCallback count_voice = [](const Voice* v, void* context) -> bool {
            if (v && v->voice_id && *v->voice_id) ++*static_cast<int*>(context);
            return true;
        };
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, void*, VoiceCallback)>(acc, 0x40)(acc, &voices, count_voice) == S_OK,
                    "PKT-30 C-06: voice enumeration");
        void* synth = nullptr;
        const HRESULT created = Slot<HRESULT(WINAPI*)(void*, void**)>(acc, 0x48)(acc, &synth);
        ok &= Check(SUCCEEDED(created) && synth, "PKT-30 C-06: XSpeechSynthesizerCreate returns a handle");
        if (synth && voices > 0) {
            void* stream = nullptr;
            std::size_t size = 0, used = 0;
            ok &= Check(Slot<HRESULT(WINAPI*)(void*, void*)>(acc, 0x58)(acc, synth) == S_OK &&
                            Slot<HRESULT(WINAPI*)(void*, void*, const char*, void**)>(acc, 0x68)(acc, synth, "Test", &stream) == S_OK &&
                            stream && Slot<HRESULT(WINAPI*)(void*, void*, std::size_t*)>(acc, 0x78)(acc, stream, &size) == S_OK &&
                            size > 44u, "PKT-30 C-06: text to speech produced no audio");
            std::vector<std::uint8_t> wave(size);
            const auto get_data = Slot<HRESULT(WINAPI*)(void*, void*, std::size_t, void*, std::size_t*)>(acc, 0x80);
            ok &= Check(size && get_data(acc, stream, size - 1, wave.data(), &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
                            get_data(acc, stream, size, wave.data(), &used) == S_OK && used == size &&
                            std::memcmp(wave.data(), "RIFF", 4) == 0 && std::memcmp(wave.data() + 8, "WAVE", 4) == 0,
                        "PKT-30 C-06: the speech stream is a RIFF/WAVE file");
            Slot<HRESULT(WINAPI*)(void*, void*)>(acc, 0x70)(acc, stream);
            // AUD-30 (A30-04/05/06): a voice created on a thread in a single-threaded apartment serves other threads;
            // two threads speak on one voice while a third closes it. Every call returns S_OK or E_INVALIDARG for a
            // closed handle, every stream is a complete file, and nothing faults.
            void* shared = nullptr;
            std::thread sta([&] {
                (void)CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                (void)Slot<HRESULT(WINAPI*)(void*, void**)>(acc, 0x48)(acc, &shared);
                CoUninitialize();
            });
            sta.join();
            ok &= Check(shared != nullptr, "AUD-30: a voice created on an STA thread");
            std::atomic<int> bad{0}, spoken{0};
            const auto speaker = [&] {
                for (int i = 0; i < 4; ++i) {
                    void* out = nullptr;
                    const HRESULT hr = Slot<HRESULT(WINAPI*)(void*, void*, const char*, void**)>(acc, 0x68)(acc, shared, "Race", &out);
                    if (hr == S_OK && out) {
                        std::size_t n = 0;
                        if (Slot<HRESULT(WINAPI*)(void*, void*, std::size_t*)>(acc, 0x78)(acc, out, &n) != S_OK || n <= 44u) ++bad;
                        Slot<HRESULT(WINAPI*)(void*, void*)>(acc, 0x70)(acc, out);
                        ++spoken;
                    } else if (hr != E_INVALIDARG) {
                        ++bad;
                    }
                }
            };
            std::thread a(speaker), b(speaker);
            Sleep(30);
            std::thread closer([&] { (void)Slot<HRESULT(WINAPI*)(void*, void*)>(acc, 0x50)(acc, shared); });
            a.join();
            b.join();
            closer.join();
            ok &= Check(bad.load() == 0, "AUD-30: concurrent speech on one voice returned a failure or an empty stream");
            std::printf("[INFO] AUD-30 speech race: %d streams spoken before the close\n", spoken.load());
        } else {
            std::printf("[INFO] PKT-30 C-06: no SAPI voice installed (%d); synthesis not checked\n", voices);
        }
        if (synth) Slot<HRESULT(WINAPI*)(void*, void*)>(acc, 0x50)(acc, synth);
        ok &= Check(Slot<HRESULT(WINAPI*)(void*)>(acc, 0xB0)(acc) == E_NOTIMPL,
                    "PKT-30 C-06: negative control, an unused slot must report E_NOTIMPL");
        Slot<ULONG(WINAPI*)(void*)>(acc, 0x10)(acc);
        if (!ok) return 1;
        std::printf("[PASS] PKT-30 XAccessibility provider (captions, contrast, speech to text, SAPI speech synthesis)\n");
    }

    // 3. XTaskQueue (Manual + ThreadPool) & XAsync test
    void* tq_obj = nullptr;
    pQuery(&kAllProviders[0], kAllProviders[0], &tq_obj);
    xsx::xgr::XTaskQueueHandle manual_q = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XTaskQueueDispatchMode, xsx::xgr::XTaskQueueDispatchMode, xsx::xgr::XTaskQueueHandle*)>(tq_obj, 0x60)(
            tq_obj, static_cast<xsx::xgr::XTaskQueueDispatchMode>(0), static_cast<xsx::xgr::XTaskQueueDispatchMode>(0), &manual_q)),
            "XTaskQueueCreate failed")) return 1;

    std::atomic<int> work_ran{0};
    xsx::xgr::XAsyncBlock ab{};
    ab.queue = manual_q;
    ab.context = &work_ran;
    ab.callback = &OnAsyncComplete;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, xsx::xgr::XAsyncWork)>(tq_obj, 0x30)(
            tq_obj, &ab, [](xsx::xgr::XAsyncBlock* a) -> HRESULT {
                static_cast<std::atomic<int>*>(a->context)->fetch_add(10, std::memory_order_acq_rel);
                return S_OK;
            })), "XAsyncRun failed")) return 1;

    if (!Check(work_ran.load() == 0, "GDK dispatch mode 0 ran work before manual dispatch")) return 1;
    // Pump manual Work then Completion
    if (!Check(Slot<bool(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, xsx::xgr::XTaskQueuePort, std::uint32_t)>(tq_obj, 0x80)(
            tq_obj, manual_q, xsx::xgr::XTaskQueuePort::Work, 100), "Manual Work dispatch failed")) return 1;
    if (!Check(Slot<bool(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, xsx::xgr::XTaskQueuePort, std::uint32_t)>(tq_obj, 0x80)(
            tq_obj, manual_q, xsx::xgr::XTaskQueuePort::Completion, 100), "Manual Completion dispatch failed")) return 1;
    if (!Check(work_ran.load() == 11, "Manual XAsyncRun + completion callback count mismatch")) return 1;

    // AUD-03 regression: real Win32 RegisterWaiter + SetEvent + UnregisterWaiter
    {
        HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::atomic<int> waiter_hits{0};
        xsx::xgr::XTaskQueueRegistrationToken wtok{};
        const HRESULT hr_wait = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, xsx::xgr::XTaskQueuePort,
                                                      HANDLE, void*, xsx::xgr::XTaskQueueCallback,
                                                      xsx::xgr::XTaskQueueRegistrationToken*)>(tq_obj, 0xA0)(
            tq_obj, manual_q, xsx::xgr::XTaskQueuePort::Work, ev, &waiter_hits,
            [](void* ctx, bool canceled) {
                if (!canceled && ctx) {
                    static_cast<std::atomic<int>*>(ctx)->fetch_add(1, std::memory_order_acq_rel);
                }
            },
            &wtok);
        if (!Check(SUCCEEDED(hr_wait) && wtok.token != 0, "RegisterWaiter failed")) {
            if (ev) CloseHandle(ev);
            return 1;
        }
        SetEvent(ev);
        if (!Check(Slot<bool(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, xsx::xgr::XTaskQueuePort, std::uint32_t)>(tq_obj, 0x80)(
                tq_obj, manual_q, xsx::xgr::XTaskQueuePort::Work, 500), "RegisterWaiter dispatch timed out")) {
            CloseHandle(ev);
            return 1;
        }
        if (!Check(waiter_hits.load() == 1, "RegisterWaiter callback did not run")) {
            CloseHandle(ev);
            return 1;
        }
        Slot<void(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, xsx::xgr::XTaskQueueRegistrationToken)>(tq_obj, 0xA8)(
            tq_obj, manual_q, wtok);
        CloseHandle(ev);
    }

    // PKT-31 (RA C-05): thread-pool ports grow while callbacks block, serialized ports run in parallel with each other
    // and keep their own order. Before, every thread-pool port shared two workers and every serialized port shared
    // one: each of the first two scenarios waited out its 10 s timeout instead of completing.
    {
        using Mode = xsx::xgr::XTaskQueueDispatchMode;
        using Create = HRESULT(WINAPI*)(void*, Mode, Mode, xsx::xgr::XTaskQueueHandle*);
        using Submit = HRESULT(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, xsx::xgr::XTaskQueuePort, void*, xsx::xgr::XTaskQueueCallback);
        using Close = void(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle);
        const auto create = Slot<Create>(tq_obj, 0x60);
        const auto submit = Slot<Submit>(tq_obj, 0x90);
        const auto close = Slot<Close>(tq_obj, 0x88);
        xsx::xgr::XTaskQueueHandle pool_q = nullptr, serial_a = nullptr, serial_b = nullptr;
        bool ok = Check(SUCCEEDED(create(tq_obj, Mode::ThreadPool, Mode::ThreadPool, &pool_q)) &&
                            SUCCEEDED(create(tq_obj, Mode::SerializedThreadPool, Mode::SerializedThreadPool, &serial_a)) &&
                            SUCCEEDED(create(tq_obj, Mode::SerializedThreadPool, Mode::SerializedThreadPool, &serial_b)),
                        "PKT-31 C-05: queue creation failed");
        struct Gate {
            HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            HANDLE b_ran = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            std::atomic<int> done{0};
            std::atomic<bool> a_saw_b{false};
            std::atomic<int> active{0}, max_active{0};
            std::vector<int> order;
            std::mutex order_mutex;
        };
        static Gate gate;
        const auto wait_done = [](int target) {
            for (int waited = 0; gate.done.load() < target && waited < 5000; waited += 5) Sleep(5);
            return gate.done.load() >= target;
        };
        if (ok) {
            // Two callbacks block until a third releases them: that needs a third thread.
            const xsx::xgr::XTaskQueueCallback blocker = [](void*, bool) {
                WaitForSingleObject(gate.release, 10000);
                gate.done.fetch_add(1);
            };
            submit(tq_obj, pool_q, xsx::xgr::XTaskQueuePort::Work, nullptr, blocker);
            submit(tq_obj, pool_q, xsx::xgr::XTaskQueuePort::Work, nullptr, blocker);
            submit(tq_obj, pool_q, xsx::xgr::XTaskQueuePort::Work, nullptr, [](void*, bool) {
                SetEvent(gate.release);
                gate.done.fetch_add(1);
            });
            ok &= Check(wait_done(3), "PKT-31 C-05: blocking thread-pool callbacks starved a third one");
            // A serialized port waits for another serialized port.
            gate.done = 0;
            submit(tq_obj, serial_a, xsx::xgr::XTaskQueuePort::Work, nullptr, [](void*, bool) {
                gate.a_saw_b = WaitForSingleObject(gate.b_ran, 10000) == WAIT_OBJECT_0;
                gate.done.fetch_add(1);
            });
            submit(tq_obj, serial_b, xsx::xgr::XTaskQueuePort::Work, nullptr, [](void*, bool) {
                SetEvent(gate.b_ran);
                gate.done.fetch_add(1);
            });
            ok &= Check(wait_done(2) && gate.a_saw_b.load(), "PKT-31 C-05: one serialized port blocked another one");
            // Negative control: one serialized port still runs its items one at a time, in submission order.
            gate.done = 0;
            for (int i = 0; i < 64; ++i) {
                submit(tq_obj, serial_a, xsx::xgr::XTaskQueuePort::Work, reinterpret_cast<void*>(static_cast<std::intptr_t>(i)),
                       [](void* c, bool) {
                           const int now = gate.active.fetch_add(1) + 1;
                           int seen = gate.max_active.load();
                           while (now > seen && !gate.max_active.compare_exchange_weak(seen, now)) {}
                           {
                               std::lock_guard lock(gate.order_mutex);
                               gate.order.push_back(static_cast<int>(reinterpret_cast<std::intptr_t>(c)));
                           }
                           Sleep(0);
                           gate.active.fetch_sub(1);
                           gate.done.fetch_add(1);
                       });
            }
            bool in_order = wait_done(64) && gate.order.size() == 64u;
            for (std::size_t i = 0; in_order && i < gate.order.size(); ++i) in_order = gate.order[i] == static_cast<int>(i);
            ok &= Check(in_order && gate.max_active.load() == 1, "PKT-31 C-05: a serialized port ran items in parallel or out of order");
        }
        for (auto q : {pool_q, serial_a, serial_b})
            if (q) close(tq_obj, q);
        if (!ok) return 1;
        std::printf("[PASS] PKT-31 task queues: thread-pool ports grow, serialized ports are independent and ordered\n");
    }

    // AUD-31 (A31-03/04/05): termination as in the GDK's TaskQueue. Pending items run on the port's own dispatch with
    // canceled set, the termination callback runs behind them on the ports, and a terminated queue refuses new items
    // with E_ABORT without calling them. Before, Terminate ran the pending items and the callback on its own thread at
    // once, and a submission after it called the callback on the submitting thread and returned S_OK.
    {
        using Mode = xsx::xgr::XTaskQueueDispatchMode;
        using Port = xsx::xgr::XTaskQueuePort;
        using Create = HRESULT(WINAPI*)(void*, Mode, Mode, xsx::xgr::XTaskQueueHandle*);
        using Submit = HRESULT(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, Port, void*, xsx::xgr::XTaskQueueCallback);
        using Dispatch = bool(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, Port, std::uint32_t);
        using Terminate = HRESULT(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle, bool, void*, xsx::xgr::XTaskQueueTerminatedCallback);
        using Close = void(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle);
        const auto create = Slot<Create>(tq_obj, 0x60);
        const auto submit = Slot<Submit>(tq_obj, 0x90);
        const auto dispatch = Slot<Dispatch>(tq_obj, 0x80);
        const auto terminate = Slot<Terminate>(tq_obj, 0xB0);
        const auto close = Slot<Close>(tq_obj, 0x88);
        struct TermState {
            std::atomic<int> canceled{0}, uncanceled{0}, terminated{0};
            std::atomic<int> items_before_term{-1};
            DWORD term_thread = 0;
            HANDLE release = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            std::atomic<bool> blocker_done{false};
        };
        static TermState ts;
        const xsx::xgr::XTaskQueueCallback count = [](void*, bool canceled) {
            (canceled ? ts.canceled : ts.uncanceled).fetch_add(1);
        };
        const xsx::xgr::XTaskQueueTerminatedCallback on_term = [](void*) {
            ts.items_before_term = ts.canceled.load() + ts.uncanceled.load();
            ts.term_thread = GetCurrentThreadId();
            ts.terminated.fetch_add(1);
        };
        bool ok = true;
        // Manual queue: nothing runs until the title dispatches; the items come canceled, then the termination.
        xsx::xgr::XTaskQueueHandle mq = nullptr;
        ok &= Check(SUCCEEDED(create(tq_obj, Mode::Manual, Mode::Manual, &mq)), "AUD-31: manual queue creation failed");
        if (ok) {
            submit(tq_obj, mq, Port::Work, nullptr, count);
            submit(tq_obj, mq, Port::Work, nullptr, count);
            ok &= Check(SUCCEEDED(terminate(tq_obj, mq, false, nullptr, on_term)), "AUD-31: Terminate(no wait) failed");
            ok &= Check(ts.canceled.load() == 0 && ts.uncanceled.load() == 0 && ts.terminated.load() == 0,
                        "AUD-31 A31-05: Terminate ran a manual port's items or its callback on the terminating thread");
            ok &= Check(submit(tq_obj, mq, Port::Work, nullptr, count) == E_ABORT,
                        "AUD-31 A31-04: a submission to a terminating queue did not return E_ABORT");
            for (int i = 0; i < 8 && ts.terminated.load() == 0; ++i) {
                (void)dispatch(tq_obj, mq, Port::Work, 0);
                (void)dispatch(tq_obj, mq, Port::Completion, 0);
            }
            ok &= Check(ts.canceled.load() == 2 && ts.uncanceled.load() == 0,
                        "AUD-31: the pending items of a terminated manual port did not run canceled on Dispatch");
            ok &= Check(ts.terminated.load() == 1 && ts.items_before_term.load() == 2 && ts.term_thread == GetCurrentThreadId(),
                        "AUD-31 A31-03: the termination callback did not run once, behind the items, on the dispatching thread");
            close(tq_obj, mq);
        }
        // Serialized queue: the termination waits for the running item; a waiting Terminate returns after the callback.
        ts.canceled = 0;
        ts.uncanceled = 0;
        ts.terminated = 0;
        xsx::xgr::XTaskQueueHandle sq = nullptr;
        ok &= Check(SUCCEEDED(create(tq_obj, Mode::SerializedThreadPool, Mode::SerializedThreadPool, &sq)),
                    "AUD-31: serialized queue creation failed");
        if (ok) {
            submit(tq_obj, sq, Port::Work, nullptr, [](void*, bool) {
                WaitForSingleObject(ts.release, 10000);
                ts.blocker_done = true;
            });
            Sleep(20);
            ok &= Check(SUCCEEDED(terminate(tq_obj, sq, false, nullptr, on_term)), "AUD-31: Terminate(no wait) failed");
            Sleep(20);
            ok &= Check(ts.terminated.load() == 0, "AUD-31 A31-03: the termination callback ran while an item still ran");
            SetEvent(ts.release);
            for (int i = 0; i < 500 && ts.terminated.load() == 0; ++i) Sleep(10);
            ok &= Check(ts.terminated.load() == 1 && ts.blocker_done.load(), "AUD-31: the serialized queue did not terminate after its item");
            close(tq_obj, sq);
        }
        // Thread-pool queue: Terminate(wait) returns after the callback; later submissions are refused.
        ts.terminated = 0;
        xsx::xgr::XTaskQueueHandle pq = nullptr;
        ok &= Check(SUCCEEDED(create(tq_obj, Mode::ThreadPool, Mode::ThreadPool, &pq)), "AUD-31: pool queue creation failed");
        if (ok) {
            ok &= Check(SUCCEEDED(terminate(tq_obj, pq, true, nullptr, on_term)) && ts.terminated.load() == 1,
                        "AUD-31: Terminate(wait) returned before its callback");
            const int before = ts.canceled.load() + ts.uncanceled.load();
            ok &= Check(submit(tq_obj, pq, Port::Work, nullptr, count) == E_ABORT, "AUD-31 A31-04: a terminated queue took an item");
            Sleep(20);
            ok &= Check(ts.canceled.load() + ts.uncanceled.load() == before, "AUD-31 A31-04: a refused item was called");
            close(tq_obj, pq);
        }
        if (!ok) return 1;
        std::printf("[PASS] AUD-31 task queue termination: items run canceled on their port, callback behind them, E_ABORT after\n");
    }

    // AUD-30 (A30-01/02/03): the slots the title's own thunks call (game_scarlett_master.exe, XCurl.dll and
    // libHttpClient.GDK.dll hold the GDKX thunk code with these offsets) reach the APIs of those names. Before,
    // XUser +0x48..+0x60 were swapped, XStore +0x28 duplicated a context into a product-kind argument, XNetworking
    // +0x18 started a security query, persistent local storage returned 7 without its outputs, XPackage +0x48 called
    // the token as a callback, provider 8836FE87 answered every feature with "unavailable", and bool APIs without an
    // implementation returned true (the low byte of E_NOTIMPL).
    {
        bool ok = true;
        const auto view = [&](int index) {
            void* obj = nullptr;
            pQuery(&kAllProviders[index], kAllProviders[index], &obj);
            return obj;
        };
        // XUser: GetLocalId +0x48, FindUserByLocalId +0x50, GetId +0x58, FindUserById +0x60.
        void* usr = view(1);
        xsx::xgr::XAsyncBlock add{};
        xsx::xgr::XUserHandle user = nullptr;
        Slot<HRESULT(WINAPI*)(void*, std::uint32_t, xsx::xgr::XAsyncBlock*)>(usr, 0x38)(usr, 1, &add);
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, xsx::xgr::XUserHandle*)>(usr, 0x40)(usr, &add, &user);
        std::uint64_t local = 0, xuid = 0;
        ok &= Check(user && Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, std::uint64_t*)>(usr, 0x48)(usr, user, &local) == S_OK &&
                        local == 1u, "AUD-30: XUser +0x48 is XUserGetLocalId");
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, std::uint64_t*)>(usr, 0x58)(usr, user, &xuid) == S_OK &&
                        xuid == 0x000901F9F8A7B6C5ULL, "AUD-30: XUser +0x58 is XUserGetId");
        // XThread provider: XGameRuntimeIsFeatureAvailable(XTaskQueue = 16) and (XGameStreaming = 21).
        void* thr = view(8);
        using Feature = bool(WINAPI*)(void*, std::uint32_t);
        ok &= Check(Slot<Feature>(thr, 0x18)(thr, 16u) && !Slot<Feature>(thr, 0x18)(thr, 21u),
                    "AUD-30: 8836FE87 +0x18 is XGameRuntimeIsFeatureAvailable");
        // XThread time sensitivity on the XAsync/XTaskQueue provider: Set +0xD8, Verify +0xE0, Is +0xF0.
        using SetTs = HRESULT(WINAPI*)(void*, bool);
        using IsTs = bool(WINAPI*)(void*);
        ok &= Check(Slot<SetTs>(tq_obj, 0xD8)(tq_obj, true) == S_OK && Slot<IsTs>(tq_obj, 0xF0)(tq_obj) &&
                        Slot<HRESULT(WINAPI*)(void*)>(tq_obj, 0xE0)(tq_obj) == S_OK &&
                        Slot<SetTs>(tq_obj, 0xD8)(tq_obj, false) == S_OK && !Slot<IsTs>(tq_obj, 0xF0)(tq_obj),
                    "AUD-30: XThreadSetTimeSensitive/IsTimeSensitive are +0xD8/+0xF0 of 073B7DCB");
        // XNetworking +0x18: QueryPreferredLocalUdpMultiplayerPort(port*) writes the port and reports offline.
        void* net = view(10);
        std::uint16_t port = 0xFFFF;
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, std::uint16_t*)>(net, 0x18)(net, &port) == HRESULT_FROM_WIN32(ERROR_NETWORK_UNREACHABLE) &&
                        port == 0u, "AUD-30: XNetworking +0x18 is QueryPreferredLocalUdpMultiplayerPort");
        xsx::xgr::XTaskQueueRegistrationToken hint{};
        using Reg = HRESULT(WINAPI*)(void*, void*, void*, void*, xsx::xgr::XTaskQueueRegistrationToken*);
        using Unreg = bool(WINAPI*)(void*, xsx::xgr::XTaskQueueRegistrationToken, bool);
        ok &= Check(Slot<Reg>(net, 0x80)(net, nullptr, nullptr, reinterpret_cast<void*>(&OnAsyncComplete), &hint) == S_OK &&
                        Slot<Unreg>(net, 0x88)(net, hint, false) && !Slot<Unreg>(net, 0x88)(net, hint, false),
                    "AUD-30: XNetworking connectivity-hint registration (+0x80/+0x88)");
        // Persistent local storage: +0x18 size, +0x20 path "T:\", +0x28 space within the title's 2048 MB quota.
        void* pls = view(17);
        std::size_t pls_size = 0, used = 0;
        char path[16]{};
        struct Space { std::uint64_t available, total_free, used, total; } space{};
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, std::size_t*)>(pls, 0x18)(pls, &pls_size) == S_OK && pls_size == 4u &&
                        Slot<HRESULT(WINAPI*)(void*, std::size_t, char*, std::size_t*)>(pls, 0x20)(pls, sizeof(path), path, &used) == S_OK &&
                        std::strcmp(path, "T:\\") == 0 && used == 4u,
                    "AUD-30: persistent local storage path (+0x18/+0x20) is T:\\");
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, Space*)>(pls, 0x28)(pls, &space) == S_OK &&
                        space.total_free <= space.total && space.available <= space.total_free,
                    "AUD-30: persistent local storage space (+0x28)");
        // XPackage: an installation monitor reports the installed package; +0x48 registers for its progress.
        void* pkg = view(4);
        void* monitor = nullptr;
        struct Progress { std::uint64_t total, installed, launch; bool launchable, completed; } progress{};
        ok &= Check(Slot<HRESULT(WINAPI*)(void*, const char*, std::uint32_t, const void*, std::uint32_t, void*, void**)>(pkg, 0x28)(
                        pkg, "GTA6", 0u, nullptr, 0u, nullptr, &monitor) == S_OK && monitor, "AUD-30: XPackage +0x28 monitor");
        if (monitor) {
            Slot<void(WINAPI*)(void*, void*, Progress*)>(pkg, 0x38)(pkg, monitor, &progress);
            xsx::xgr::XTaskQueueRegistrationToken prog{};
            ok &= Check(progress.completed && progress.launchable && progress.installed == progress.total,
                        "AUD-30: XPackage +0x38 progress of the installed package");
            ok &= Check(Slot<HRESULT(WINAPI*)(void*, void*, void*, void*, xsx::xgr::XTaskQueueRegistrationToken*)>(pkg, 0x48)(
                            pkg, monitor, nullptr, reinterpret_cast<void*>(&OnAsyncComplete), &prog) == S_OK &&
                            Slot<bool(WINAPI*)(void*, void*, xsx::xgr::XTaskQueueRegistrationToken, bool)>(pkg, 0x50)(pkg, monitor, prog, false),
                        "AUD-30: XPackage +0x48/+0x50 progress registration");
            Slot<void(WINAPI*)(void*, void*)>(pkg, 0x30)(pkg, monitor);
        }
        // XStore: +0x80 no further pages, bool APIs no longer read true from E_NOTIMPL.
        void* store = view(2);
        ok &= Check(!Slot<bool(WINAPI*)(void*, void*)>(store, 0x80)(store, nullptr), "AUD-30: XStoreProductsQueryHasMorePages read true");
        // XAppBroadcast (186D5592): not broadcasting.
        void* broadcast = view(15);
        ok &= Check(!Slot<bool(WINAPI*)(void*)>(broadcast, 0x18)(broadcast), "AUD-30: XAppBroadcastIsAppBroadcasting read true");
        for (void* obj : {usr, thr, net, pls, pkg, store, broadcast})
            if (obj) Slot<ULONG(WINAPI*)(void*)>(obj, 0x10)(obj);
        if (!ok) return 1;
        std::printf("[PASS] AUD-30 GDK slots as the title's thunks call them (XUser, XThread, XNetworking, PLS, XPackage, XStore)\n");
    }

    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*)>(tq_obj, 0xE8)(tq_obj)), "XAsyncTaskQueue+0xE8 failed")) return 1;
    Slot<void(WINAPI*)(void*, xsx::xgr::XTaskQueueHandle)>(tq_obj, 0x88)(tq_obj, manual_q);
    std::printf("[PASS] XTaskQueue Manual, RegisterWaiter, +0xE8 & XAsyncRun passed\n");

    // 4. XSystem / XAnalytics / XGameTitle / XPackage+0x138 / XDisplay+0x20 checks
    {
        void* pkg_obj = nullptr;
        pQuery(&kAllProviders[4], kAllProviders[4], &pkg_obj);
        int pkg_hits = 0;
        const HRESULT phr = Slot<HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, void*, bool(CALLBACK*)(void*, const void*))>(
            pkg_obj, 0x138)(pkg_obj, 0u, 0u, &pkg_hits, [](void* ctx, const void* det) -> bool {
            if (ctx && det) ++(*static_cast<int*>(ctx));
            return true;
        });
        Slot<ULONG(WINAPI*)(void*)>(pkg_obj, 0x10)(pkg_obj);
        if (!Check(SUCCEEDED(phr) && pkg_hits == 1, "XPackage+0x138 enumerate failed")) return 1;

        void* disp_obj = nullptr;
        pQuery(&kAllProviders[16], kAllProviders[16], &disp_obj);
        std::uint8_t hdr_info[24]{};
        std::memset(hdr_info, 0xAA, sizeof(hdr_info));
        const std::uint32_t hdr_rc = Slot<std::uint32_t(WINAPI*)(void*, std::uint32_t, void*)>(disp_obj, 0x20)(disp_obj, 0u, hdr_info);
        Slot<ULONG(WINAPI*)(void*)>(disp_obj, 0x10)(disp_obj);
        std::uint8_t expected_hdr[24]{};
        std::memset(expected_hdr + 12, 0xAA, 12);
        if (!Check(hdr_rc == 2u && std::memcmp(hdr_info, expected_hdr, sizeof(hdr_info)) == 0,
                   "XDisplay must return Disabled and write exactly three floats")) return 1;
        void* sys_obj = nullptr;
        pQuery(&kAllProviders[5], kAllProviders[5], &sys_obj);
        // Slots as the title calls them: +0x18 console ID (39 bytes), +0x20 sandbox ID (16 bytes,
        // compared with "RETAIL" by the title), +0x28 app-specific device ID (45 bytes).
        using IdFn = HRESULT(WINAPI*)(void*, std::size_t, char*, std::size_t*);
        const auto id_call = [&](std::size_t off, std::size_t sz, char* buf, std::size_t* used_out) {
            return Slot<IdFn>(sys_obj, off)(sys_obj, sz, buf, used_out);
        };
        char cid[64]{};
        std::size_t used = 0;
        const bool console_ok = id_call(0x18, 38, cid, &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
                                SUCCEEDED(id_call(0x18, 39, cid, &used)) && used <= 39 &&
                                std::strcmp(cid, "00000000.00000000.00000000.00000000") == 0;
        char sandbox[16]{};
        const bool sandbox_ok = id_call(0x20, 15, sandbox, &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
                                SUCCEEDED(id_call(0x20, 16, sandbox, &used)) && std::strcmp(sandbox, "RETAIL") == 0;
        char device[64]{};
        const bool device_ok = id_call(0x28, 44, device, &used) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
                               SUCCEEDED(id_call(0x28, 45, device, &used)) && used == 45;
        if (!Check(console_ok && sandbox_ok && device_ok,
                   "XSystem console ID (+0x18, 39 B), sandbox ID (+0x20, 16 B) and device ID (+0x28, 45 B) contracts failed")) return 1;
        Slot<ULONG(WINAPI*)(void*)>(sys_obj, 0x10)(sys_obj);

        void* an_obj = nullptr;
        pQuery(&kAllProviders[6], kAllProviders[6], &an_obj);
        xsx::xgr::XSystemAnalyticsInfo ainfo{};
        Slot<xsx::xgr::XSystemAnalyticsInfo*(WINAPI*)(void*, xsx::xgr::XSystemAnalyticsInfo*)>(an_obj, 0x18)(an_obj, &ainfo);
        if (!Check(std::strcmp(ainfo.family, "Xbox.Scarlett") == 0 && std::strcmp(ainfo.form, "Xbox Series X") == 0,
                   "XSystemGetAnalyticsInfo mismatch")) return 1;
        Slot<ULONG(WINAPI*)(void*)>(an_obj, 0x10)(an_obj);

        void* tid_obj = nullptr;
        pQuery(&kAllProviders[7], kAllProviders[7], &tid_obj);
        std::uint32_t title_id = 0;
        Slot<HRESULT(WINAPI*)(void*, std::uint32_t*)>(tid_obj, 0x18)(tid_obj, &title_id);
        if (!Check(title_id == 0x7952987Au, "XGameGetXboxTitleId != 0x7952987A")) return 1;
        Slot<ULONG(WINAPI*)(void*)>(tid_obj, 0x10)(tid_obj);
    }

    // 5. XUser & XStore checks
    xsx::xgr::XUserHandle user_h = nullptr;
    {
        void* usr_obj = nullptr;
        pQuery(&kAllProviders[1], kAllProviders[1], &usr_obj);
        xsx::xgr::XAsyncBlock uab{};
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint32_t, xsx::xgr::XAsyncBlock*)>(usr_obj, 0x38)(usr_obj, 1, &uab)),
                   "XUserAddAsync failed")) return 1;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, xsx::xgr::XUserHandle*)>(usr_obj, 0x40)(usr_obj, &uab, &user_h)) && user_h != nullptr,
                   "XUserAddResult failed")) return 1;
        char gtag[32]{};
        std::size_t gused = 0;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, std::uint32_t, std::size_t, char*, std::size_t*)>(usr_obj, 0x78)(
            usr_obj, user_h, 0, sizeof(gtag), gtag, &gused);
        if (!Check(std::strcmp(gtag, "PlayerOne") == 0, "XUserGetGamertag != PlayerOne")) return 1;

        constexpr GUID gamertag_iid = MakeGuid(0xCEF4FAC0,0x7676,0x4A94,0xA1,0x19,0x4C,0x43,0xF9,0xEB,0x5B,0x74);
        void* tag_view = nullptr;
        if (!Check(pQuery(&kAllProviders[1], gamertag_iid, &tag_view) == S_OK && tag_view != usr_obj,
                   "Gamertag IID must resolve its own method table")) return 1;
        using GetTag = HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, std::uint32_t, std::size_t, char*, std::size_t*);
        const auto get_tag = Slot<GetTag>(tag_view, 0x18);
        for (auto component : {0u, 1u, 3u}) {
            gtag[0] = '\0';
            if (!Check(get_tag(tag_view, user_h, component, sizeof(gtag), gtag, nullptr) == S_OK &&
                       std::strcmp(gtag, "PlayerOne") == 0, "Gamertag extension first slot")) return 1;
        }
        if (!Check(get_tag(tag_view, user_h, 2, 1, gtag, &gused) == S_OK && gused == 1 && !gtag[0] &&
                   get_tag(tag_view, user_h, 4, sizeof(gtag), gtag, &gused) == E_INVALIDARG &&
                   get_tag(tag_view, user_h, 0, 1, gtag, &gused) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) &&
                   gused == sizeof("PlayerOne"), "Gamertag component and buffer contract")) return 1;
        auto* extended = static_cast<IUnknown*>(tag_view);
        IUnknown* identity = nullptr;
        if (!Check(extended->QueryInterface(IID_PPV_ARGS(&identity)) == S_OK && identity == usr_obj,
                   "Both XUser views must have one IUnknown identity")) return 1;
        void* missing = tag_view;
        if (!Check(identity->QueryInterface(kAllProviders[0], &missing) == E_NOINTERFACE && !missing &&
                   pQuery(&kAllProviders[0], gamertag_iid, &missing) == E_NOINTERFACE && !missing,
                   "Unsupported interface must not return a different ABI")) return 1;
        identity->Release();
        extended->Release();

        xsx::xgr::XAsyncBlock tab{};
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, std::uint32_t, const char*, const char*, std::size_t, const void*, std::size_t, const void*, xsx::xgr::XAsyncBlock*)>(
            usr_obj, 0xB8)(usr_obj, user_h, 0, "GET", "https://auth.xboxlive.com/", 0, nullptr, 0, nullptr, &tab);
        std::size_t tsz = 0;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, std::size_t*)>(usr_obj, 0xC0)(usr_obj, &tab, &tsz);
        std::vector<std::uint8_t> tbuf(tsz);
        xsx::xgr::XUserGetTokenAndSignatureData* tdata = nullptr;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, std::size_t, void*, xsx::xgr::XUserGetTokenAndSignatureData**, std::size_t*)>(
            usr_obj, 0xC8)(usr_obj, &tab, tbuf.size(), tbuf.data(), &tdata, &tsz);
        if (!Check(tdata && tdata->token && std::strncmp(tdata->token, "XBL3.0", 6) == 0, "Offline XBL token check failed")) return 1;

        void* st_obj = nullptr;
        pQuery(&kAllProviders[2], kAllProviders[2], &st_obj);
        xsx::xgr::XStoreContextHandle sctx = nullptr;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, xsx::xgr::XStoreContextHandle*)>(st_obj, 0x18)(st_obj, user_h, &sctx);
        xsx::xgr::XAsyncBlock lab{};
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XStoreContextHandle, xsx::xgr::XAsyncBlock*)>(st_obj, 0xE0)(st_obj, sctx, &lab);
        xsx::xgr::XStoreGameLicense slic{};
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, xsx::xgr::XStoreGameLicense*)>(st_obj, 0xE8)(st_obj, &lab, &slic);
        if (!Check(slic.isActive && !slic.isTrial && std::strcmp(slic.skuStoreId, "9NL3WWNZLZZN") == 0,
                   "XStoreGameLicense check failed")) return 1;
        xsx::xgr::XAsyncBlock add_on{};
        xsx::xgr::XStoreLicenseHandle unavailable = nullptr;
        const auto acquire_add_on = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XStoreContextHandle, const char*, xsx::xgr::XAsyncBlock*)>(st_obj, 0x238);
        const auto acquire_result = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, xsx::xgr::XStoreLicenseHandle*)>(st_obj, 0x240);
        if (!Check(acquire_add_on(st_obj, sctx, "TestProduct", &add_on) == S_OK &&
                   Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, bool)>(tq_obj, 0x18)(tq_obj, &add_on, true) == E_NOTIMPL &&
                   acquire_result(st_obj, &add_on, &unavailable) == E_NOTIMPL && !unavailable,
                   "Unavailable Store service must complete requests with a failure and no license")) return 1;
        Slot<void(WINAPI*)(void*, xsx::xgr::XStoreContextHandle)>(st_obj, 0x20)(st_obj, sctx);
        Slot<ULONG(WINAPI*)(void*)>(st_obj, 0x10)(st_obj);

        Slot<void(WINAPI*)(void*, xsx::xgr::XUserHandle)>(usr_obj, 0x20)(usr_obj, user_h);
        Slot<ULONG(WINAPI*)(void*)>(usr_obj, 0x10)(usr_obj);
    }
    std::printf("[PASS] XSystem, XUser, and XStore checks passed\n");

    // 6. XGameSave disk persistence + quota + path-traversal rejection
    {
        void* gs_obj = nullptr;
        pQuery(&kAllProviders[3], kAllProviders[3], &gs_obj);
        xsx::xgr::XGameSaveProviderHandle gsp = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, const char*, bool, xsx::xgr::XGameSaveProviderHandle*)>(gs_obj, 0x18)(
                gs_obj, nullptr, "scid", false, &gsp)) && gsp != nullptr, "XGameSaveInitializeProvider failed")) return 1;

        std::int64_t quota0 = 0;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, std::int64_t*)>(gs_obj, 0x38)(gs_obj, gsp, &quota0);
        if (!Check(quota0 == xsx::xgr::kGameSaveQuotaBytes, "Initial XGameSave quota != 2048 MB")) return 1;

        // Security check: path traversal & Win32 reserved device/trailing dot names must be rejected!
        xsx::xgr::XGameSaveContainerHandle bad_cont = nullptr;
        const HRESULT hr_trav = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, const char*, xsx::xgr::XGameSaveContainerHandle*)>(gs_obj, 0x80)(
            gs_obj, gsp, "..\\escape", &bad_cont);
        if (!Check(FAILED(hr_trav) && bad_cont == nullptr, "Path traversal container '..\\escape' was not rejected!")) return 1;
        const HRESULT hr_dev = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, const char*, xsx::xgr::XGameSaveContainerHandle*)>(gs_obj, 0x80)(
            gs_obj, gsp, "CON.sav", &bad_cont);
        if (!Check(hr_dev == xsx::xgr::kErrGameSaveInvalidContainerName && bad_cont == nullptr, "Reserved device stem 'CON.sav' was not rejected!")) return 1;
        const HRESULT hr_dot = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, const char*, xsx::xgr::XGameSaveContainerHandle*)>(gs_obj, 0x80)(
            gs_obj, gsp, "slot1.", &bad_cont);
        if (!Check(hr_dot == xsx::xgr::kErrGameSaveInvalidContainerName && bad_cont == nullptr, "Trailing dot container 'slot1.' was not rejected!")) return 1;

        // Create container, write 2 blobs via SubmitUpdateAsync, close everything, reopen and read back!
        xsx::xgr::XGameSaveContainerHandle cont = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, const char*, xsx::xgr::XGameSaveContainerHandle*)>(gs_obj, 0x80)(
                gs_obj, gsp, "autosave0", &cont)), "CreateContainer autosave0 failed")) return 1;

        xsx::xgr::XGameSaveUpdateHandle upd = nullptr;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveContainerHandle, const char*, xsx::xgr::XGameSaveUpdateHandle*)>(gs_obj, 0xB8)(
            gs_obj, cont, "Autosave Slot", &upd);
        const std::uint8_t blobA[5] = {1, 2, 3, 4, 5};
        const char blobB[] = "LosSantos_XSX_Save";
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveUpdateHandle, const char*, const std::uint8_t*, std::size_t)>(gs_obj, 0xC8)(
            gs_obj, upd, "header", blobA, sizeof(blobA));
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveUpdateHandle, const char*, const std::uint8_t*, std::size_t)>(gs_obj, 0xC8)(
            gs_obj, upd, "payload", reinterpret_cast<const std::uint8_t*>(blobB), sizeof(blobB));

        xsx::xgr::XAsyncBlock sab{};
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveUpdateHandle, xsx::xgr::XAsyncBlock*)>(gs_obj, 0xE0)(gs_obj, upd, &sab);
        void* tq2 = nullptr;
        pQuery(&kAllProviders[0], kAllProviders[0], &tq2);
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, bool)>(tq2, 0x18)(tq2, &sab, true);
        Slot<ULONG(WINAPI*)(void*)>(tq2, 0x10)(tq2);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*)>(gs_obj, 0xE8)(gs_obj, &sab)), "SubmitUpdateAsyncResult failed")) return 1;

        Slot<void(WINAPI*)(void*, xsx::xgr::XGameSaveUpdateHandle)>(gs_obj, 0xC0)(gs_obj, upd);
        Slot<void(WINAPI*)(void*, xsx::xgr::XGameSaveContainerHandle)>(gs_obj, 0x88)(gs_obj, cont);
        Slot<void(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle)>(gs_obj, 0x30)(gs_obj, gsp);

        // Reopen provider & verify persisted data on disk
        xsx::xgr::XGameSaveProviderHandle gsp2 = nullptr;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XUserHandle, const char*, bool, xsx::xgr::XGameSaveProviderHandle*)>(gs_obj, 0x18)(
            gs_obj, nullptr, "scid", false, &gsp2);
        std::int64_t quota1 = 0;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, std::int64_t*)>(gs_obj, 0x38)(gs_obj, gsp2, &quota1);
        if (!Check(quota1 < quota0, "Quota did not decrease after writing save blobs")) return 1;

        xsx::xgr::XGameSaveContainerHandle cont2 = nullptr;
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, const char*, xsx::xgr::XGameSaveContainerHandle*)>(gs_obj, 0x80)(
            gs_obj, gsp2, "autosave0", &cont2);
        const char* bnames[2] = {"header", "payload"};
        std::uint32_t bcnt = 2;
        std::vector<std::uint8_t> rbuf(1024);
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveContainerHandle, const char**, std::uint32_t*, std::size_t, xsx::xgr::XGameSaveBlob*)>(gs_obj, 0xA0)(
                gs_obj, cont2, bnames, &bcnt, rbuf.size(), reinterpret_cast<xsx::xgr::XGameSaveBlob*>(rbuf.data()))),
                "ReadBlobData roundtrip failed")) return 1;
        auto* out_blobs = reinterpret_cast<xsx::xgr::XGameSaveBlob*>(rbuf.data());
        if (!Check(bcnt == 2 && out_blobs[0].info.size == sizeof(blobA) && std::memcmp(out_blobs[0].data, blobA, sizeof(blobA)) == 0 &&
                   out_blobs[1].info.size == sizeof(blobB) && std::memcmp(out_blobs[1].data, blobB, sizeof(blobB)) == 0,
                   "ReadBlobData payload mismatch after reopen")) return 1;

        xsx::xgr::XAsyncBlock read_ab{};
        using ReadAsync = HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveContainerHandle, const char**, std::uint32_t, xsx::xgr::XAsyncBlock*);
        using ReadResult = HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, std::size_t, xsx::xgr::XGameSaveBlob*, std::uint32_t*);
        const auto start_read = Slot<ReadAsync>(gs_obj, 0xA8);
        const auto finish_read = Slot<ReadResult>(gs_obj, 0xB0);
        const auto wait_read = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, bool)>(tq_obj, 0x18);
        const auto read_size = Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, std::size_t*)>(tq_obj, 0x20);
        std::size_t required = 0;
        if (!Check(start_read(gs_obj, cont2, bnames, 2, &read_ab) == S_OK && wait_read(tq_obj, &read_ab, true) == S_OK &&
                   read_size(tq_obj, &read_ab, &required) == S_OK && required > sizeof(blobA) + sizeof(blobB),
                   "Async save read must advertise its complete result size")) return 1;
        rbuf.assign(required, 0);
        out_blobs = reinterpret_cast<xsx::xgr::XGameSaveBlob*>(rbuf.data());
        using GenericResult = HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, const void*, std::size_t, void*, std::size_t*);
        const auto generic_result = Slot<GenericResult>(tq_obj, 0x58);
        if (!Check(generic_result(tq_obj, &read_ab, &read_ab, required, out_blobs, nullptr) == E_INVALIDARG,
                   "A mismatched async result must leave the save payload available to its provider")) return 1;
        if (!Check(FAILED(finish_read(gs_obj, &read_ab, required - 1, out_blobs, &bcnt)) &&
                   finish_read(gs_obj, &read_ab, required, out_blobs, &bcnt) == S_OK && bcnt == 2 &&
                   std::strcmp(out_blobs[0].info.name, bnames[0]) == 0 && std::strcmp(out_blobs[1].info.name, bnames[1]) == 0 &&
                   out_blobs[0].data >= rbuf.data() && out_blobs[1].data + sizeof(blobB) <= rbuf.data() + required &&
                   std::memcmp(out_blobs[0].data, blobA, sizeof(blobA)) == 0 && std::memcmp(out_blobs[1].data, blobB, sizeof(blobB)) == 0,
                   "Async save read must survive a short buffer and return caller-owned blob pointers")) return 1;

        Slot<void(WINAPI*)(void*, xsx::xgr::XGameSaveContainerHandle)>(gs_obj, 0x88)(gs_obj, cont2);
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle, const char*)>(gs_obj, 0x50)(gs_obj, gsp2, "autosave0");
        Slot<void(WINAPI*)(void*, xsx::xgr::XGameSaveProviderHandle)>(gs_obj, 0x30)(gs_obj, gsp2);
        Slot<ULONG(WINAPI*)(void*)>(gs_obj, 0x10)(gs_obj);
    }
    std::printf("[PASS] XGameSave 2048MB disk persistence & traversal protection passed\n");
    Slot<ULONG(WINAPI*)(void*)>(tq_obj, 0x10)(tq_obj);

    // 7. libHttpClient Offline Guard test (always runs against our shim)
    {
        if (!Check(SUCCEEDED(HCInitialize(nullptr)), "HCInitialize failed")) return 1;
        void* call = nullptr;
        HCHttpCallCreate(&call);
        HCHttpCallRequestSetUrl(call, "POST", "https://title.mgt.xboxlive.com/titles/7952987A");
        xsx::xgr::XAsyncBlock hcab{};
        if (!Check(SUCCEEDED(HCHttpCallPerformAsync(call, &hcab)), "HCHttpCallPerformAsync failed")) return 1;
        void* tq3 = nullptr;
        pQuery(&kAllProviders[0], kAllProviders[0], &tq3);
        Slot<HRESULT(WINAPI*)(void*, xsx::xgr::XAsyncBlock*, bool)>(tq3, 0x18)(tq3, &hcab, true);
        Slot<ULONG(WINAPI*)(void*)>(tq3, 0x10)(tq3);
        std::uint32_t sc = 999;
        HRESULT net_hr = S_OK;
        HCHttpCallResponseGetStatusCode(call, &sc);
        HCHttpCallResponseGetNetworkErrorCode(call, &net_hr, nullptr);
        if (!Check(sc == 0 && FAILED(net_hr), "libHttpClient did not return offline error")) return 1;
        HCHttpCallCloseHandle(call);
        HCCleanup();
    }
    std::printf("[PASS] libHttpClient offline guard passed\n");

    // 8. When running under xsx_launcher --run-controlled, verify WinHTTP & WS2 in-RAM guards live!
    const bool under_whp_guard = GetModuleHandleW(L"xsx_whp.dll") != nullptr;
    const bool under_ws_guard  = GetModuleHandleW(L"xsx_ws.dll") != nullptr;
    if (under_whp_guard) {
        HINTERNET hs = WinHttpOpen(L"XSXTest/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, nullptr, nullptr, 0);
        HINTERNET hc = WinHttpConnect(hs, L"xboxlive.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
        HINTERNET hr = WinHttpOpenRequest(hc, L"GET", L"/auth", nullptr, nullptr, nullptr, 0);
        const BOOL sent = WinHttpSendRequest(hr, nullptr, 0, nullptr, 0, 0, 0);
        const DWORD err = GetLastError();
        WinHttpCloseHandle(hr);
        WinHttpCloseHandle(hc);
        WinHttpCloseHandle(hs);
        if (!Check(sent == FALSE && err == 12029, "WinHTTP guard did not block outbound request with 12029")) return 1;
        std::printf("[PASS] Live WinHTTP guard blocked outbound HTTPS (err=12029)\n");
    }
    if (under_ws_guard) {
        WSADATA wsa{};
        if (!Check(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup via xsx_ws failed")) return 1;
        struct addrinfo* ai = nullptr;
        const int dns_rc = getaddrinfo("example.com", "443", nullptr, &ai);
        if (!Check(dns_rc == WSAHOST_NOT_FOUND && ai == nullptr, "WS2 guard did not block external DNS")) return 1;
        // AUD-03 regression: gethostbyname("") must not leak local LAN adapter IPs
        HMODULE h_ws = GetModuleHandleW(L"xsx_ws.dll");
        using GetHostByNameFn = struct hostent*(WSAAPI*)(const char*);
        auto fn_ghbn = h_ws ? reinterpret_cast<GetHostByNameFn>(GetProcAddress(h_ws, "gethostbyname")) : nullptr;
        if (!Check(fn_ghbn != nullptr && fn_ghbn("") == nullptr && WSAGetLastError() == WSAHOST_NOT_FOUND,
                   "WS2 guard did not block gethostbyname(\"\") LAN enumeration")) return 1;

        SOCKET ext_s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in ext_addr{};
        ext_addr.sin_family = AF_INET;
        ext_addr.sin_port = htons(53);
        inet_pton(AF_INET, "8.8.8.8", &ext_addr.sin_addr);
        const int conn_rc = connect(ext_s, reinterpret_cast<const sockaddr*>(&ext_addr), sizeof(ext_addr));
        const int conn_err = WSAGetLastError();
        closesocket(ext_s);
        if (!Check(conn_rc == SOCKET_ERROR && conn_err == WSAECONNREFUSED, "WS2 guard did not block outbound 8.8.8.8:53")) return 1;

        // Verify loopback 127.0.0.1 bind/listen/connect still works!
        SOCKET srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in lb{};
        lb.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &lb.sin_addr);
        lb.sin_port = 0;
        if (!Check(bind(srv, reinterpret_cast<const sockaddr*>(&lb), sizeof(lb)) == 0 && listen(srv, 1) == 0,
                   "Loopback bind/listen failed")) {
            closesocket(srv);
            return 1;
        }
        int lblen = sizeof(lb);
        getsockname(srv, reinterpret_cast<sockaddr*>(&lb), &lblen);
        SOCKET cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        const int lb_conn = connect(cli, reinterpret_cast<const sockaddr*>(&lb), sizeof(lb));
        closesocket(cli);
        closesocket(srv);
        if (!Check(lb_conn == 0, "Loopback 127.0.0.1 connect failed under WS2 guard")) return 1;
        std::printf("[PASS] Live WS2 guard blocked external DNS+connect while preserving 127.0.0.1 loopback\n");
    }

    pUninit();
    FreeLibrary(h_xgr);
    std::filesystem::remove_all(test_saves, ec);
    SetEnvironmentVariableW(L"XSX_SAVE_ROOT", nullptr);
    return 0;
}
