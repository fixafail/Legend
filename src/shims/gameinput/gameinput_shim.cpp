#include "shims/gameinput/gameinput_types.h"
#include "common/logger.h"

#include <xinput.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <mutex>
#include <vector>

namespace {

static_assert(offsetof(GameInputDeviceInfo, deviceId) == 0x20u, "APP_LOCAL_DEVICE_ID must sit at +0x20");
static_assert(sizeof(GameInputKeyState) == 12u, "GameInputKeyState must be 12 bytes");
static_assert(sizeof(GameInputGamepadState) == 28u, "GameInputGamepadState must be 28 bytes");

std::atomic<std::uint32_t> g_window_buttons{0};

bool TraceInput() noexcept {
    static const bool enabled = GetEnvironmentVariableW(L"XSX_TRACE_INPUT", nullptr, 0) != 0;
    return enabled;
}

using PfnXInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
using PfnXInputSetState = DWORD(WINAPI*)(DWORD, XINPUT_VIBRATION*);

std::uint64_t NowMicroseconds() noexcept {
    static const double inv_freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return (f.QuadPart > 0) ? (1000000.0 / static_cast<double>(f.QuadPart)) : 1.0;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return static_cast<std::uint64_t>(static_cast<double>(now.QuadPart) * inv_freq);
}

// PKT-36 (run #10i): the title waits on its start screen ("PLAYERONE (A)") until A is pressed; a run nobody watches
// stood there for minutes. XSX_AUTO_CONFIRM_START=1 presses A for 200 ms every 3 s from 20 s to 150 s after the
// title's first input poll; "<from>-<to>" (seconds) chooses the window, 0 or unset turns it off. A on the loading
// screens that follow does nothing; it is for unattended test runs only.
std::uint32_t AutoConfirmButtons() noexcept {
    struct Window { std::uint64_t from_us, to_us; bool on; };
    static const Window window = []() noexcept {
        wchar_t value[32]{};
        const DWORD n = GetEnvironmentVariableW(L"XSX_AUTO_CONFIRM_START", value, 32u);
        if (n == 0u || n >= 32u || (n == 1u && value[0] == L'0')) return Window{0u, 0u, false};
        unsigned long from = 20u, to = 150u;
        if (!(n == 1u && value[0] == L'1')) {
            wchar_t* end = nullptr;
            from = std::wcstoul(value, &end, 10);
            if (!end || *end != L'-') return Window{0u, 0u, false};
            to = std::wcstoul(end + 1, &end, 10);
            if (!end || *end != L'\0' || to <= from) return Window{0u, 0u, false};
        }
        char msg[96]{};
        std::snprintf(msg, sizeof(msg), "Auto-confirm: A every 3 s from %lu s to %lu s after the first input poll", from, to);
        XSX_LOG_INFO("GameInput.dll", msg);
        return Window{from * 1000000ull, to * 1000000ull, true};
    }();
    if (!window.on) return 0u;
    static const std::uint64_t first_poll = NowMicroseconds();
    const std::uint64_t since = NowMicroseconds() - first_poll;
    if (since < window.from_us || since >= window.to_us) return 0u;
    return ((since - window.from_us) % 3000000ull) < 200000ull ? static_cast<std::uint32_t>(GameInputGamepadA) : 0u;
}

struct ReadingSnapshot {
    std::uint64_t seq = 0;
    std::uint64_t timestamp = 0;
    GameInputKind kind = GameInputKindUnknown;
    GameInputGamepadState gamepad{};
    std::vector<GameInputKeyState> keys;
    GameInputMouseState mouse{};
};

bool SameInput(const ReadingSnapshot& a, const ReadingSnapshot& b) {
    if (a.kind != b.kind) return false;
    if (a.kind & GameInputKindGamepad)
        return std::memcmp(&a.gamepad, &b.gamepad, sizeof(a.gamepad)) == 0;
    if (a.kind & GameInputKindMouse)
        return a.mouse.buttons == b.mouse.buttons && a.mouse.positionX == b.mouse.positionX &&
               a.mouse.positionY == b.mouse.positionY && a.mouse.wheelX == b.mouse.wheelX &&
               a.mouse.wheelY == b.mouse.wheelY;
    return std::equal(a.keys.begin(), a.keys.end(), b.keys.begin(), b.keys.end(), [](const auto& x, const auto& y) {
        return x.scanCode == y.scanCode && x.codePoint == y.codePoint && x.virtualKey == y.virtualKey &&
               x.isDeadKey == y.isDeadKey;
    });
}

class GameInputImpl;

class GameInputDeviceImpl final : public IGameInputDevice {
public:
    GameInputDeviceImpl(GameInputKind kind, const char* tag_id, std::uint16_t vid, std::uint16_t pid,
                        PfnXInputSetState set_rumble_fn,
                        std::atomic<std::uint64_t>* rumble_cnt,
                        std::atomic<float>* last_low,
                        std::atomic<float>* last_high) noexcept
        : kind_(kind),
          set_rumble_fn_(set_rumble_fn),
          rumble_cnt_(rumble_cnt),
          last_low_(last_low),
          last_high_(last_high) {
        std::memset(&info_, 0, sizeof(info_));
        info_.infoSize = sizeof(GameInputDeviceInfo);
        info_.vendorId = vid;
        info_.productId = pid;
        info_.revisionNumber = 0x0100u;
        info_.supportedInput = kind;
        info_.deviceFamily = (kind & GameInputKindGamepad) ? GameInputFamilyXboxOne : GameInputFamilyAggregate;
        info_.capabilities = GameInputDeviceCapabilityNone;
        if (kind & GameInputKindGamepad) {
            info_.supportedRumbleMotors = static_cast<GameInputRumbleMotors>(
                GameInputRumbleLowFrequency | GameInputRumbleHighFrequency |
                GameInputRumbleLeftTrigger | GameInputRumbleRightTrigger);
            info_.supportedSystemButtons = GameInputSystemButtonGuide;
        }
        const std::size_t n = (std::min<std::size_t>)(32u, std::strlen(tag_id));
        std::memcpy(info_.deviceId.value, tag_id, n);
        std::memcpy(info_.deviceRootId.value, tag_id, n);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInputDevice)) {
            *ppvObj = static_cast<IGameInputDevice*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }

    const GameInputDeviceInfo* STDMETHODCALLTYPE GetDeviceInfo() override { return &info_; }
    GameInputDeviceStatus STDMETHODCALLTYPE GetDeviceStatus() override {
        auto status = GameInputDeviceConnected | GameInputDeviceInputEnabled;
        if (set_rumble_fn_) status |= GameInputDeviceOutputEnabled;
        return status;
    }
    void STDMETHODCALLTYPE GetBatteryState(GameInputBatteryState* state) override {
        if (state) {
            std::memset(state, 0, sizeof(*state));
            state->status = GameInputBatteryIdle;
            state->chargeRate = 1.0f;
            state->remainingCapacity = 1.0f;
            state->fullChargeCapacity = 1.0f;
        }
    }
    HRESULT STDMETHODCALLTYPE CreateForceFeedbackEffect(uint32_t, const GameInputForceFeedbackParams*, IGameInputForceFeedbackEffect** effect) override {
        if (effect) *effect = nullptr;
        return E_NOTIMPL;
    }
    bool STDMETHODCALLTYPE IsForceFeedbackMotorPoweredOn(uint32_t) override { return true; }
    void STDMETHODCALLTYPE SetForceFeedbackMotorGain(uint32_t, float) override {}
    HRESULT STDMETHODCALLTYPE SetHapticMotorState(uint32_t, const GameInputHapticFeedbackParams*) override { return S_OK; }
    void STDMETHODCALLTYPE SetRumbleState(const GameInputRumbleParams* params) override {
        const float low = params ? (std::max)(0.0f, (std::min)(1.0f, params->lowFrequency)) : 0.0f;
        const float high = params ? (std::max)(0.0f, (std::min)(1.0f, params->highFrequency)) : 0.0f;
        if (rumble_cnt_) rumble_cnt_->fetch_add(1u, std::memory_order_relaxed);
        if (last_low_) last_low_->store(low, std::memory_order_relaxed);
        if (last_high_) last_high_->store(high, std::memory_order_relaxed);
        if (set_rumble_fn_ && (kind_ & GameInputKindGamepad)) {
            XINPUT_VIBRATION vib{};
            vib.wLeftMotorSpeed = static_cast<WORD>(low * 65535.0f);
            vib.wRightMotorSpeed = static_cast<WORD>(high * 65535.0f);
            (void)set_rumble_fn_(0u, &vib);
        }
    }
    void STDMETHODCALLTYPE SetInputSynchronizationState(bool) override {}
    void STDMETHODCALLTYPE SendInputSynchronizationHint() override {}
    void STDMETHODCALLTYPE PowerOff() override {}
    HRESULT STDMETHODCALLTYPE CreateRawDeviceReport(uint32_t, GameInputRawDeviceReportKind, IGameInputRawDeviceReport** r) override {
        if (r) *r = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetRawDeviceFeature(uint32_t, IGameInputRawDeviceReport** r) override {
        if (r) *r = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetRawDeviceFeature(IGameInputRawDeviceReport*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendRawDeviceOutput(IGameInputRawDeviceReport*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SendRawDeviceOutputWithResponse(IGameInputRawDeviceReport*, IGameInputRawDeviceReport** r) override {
        if (r) *r = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE ExecuteRawDeviceIoControl(uint32_t, size_t, const void*, size_t, void*, size_t* out_sz) override {
        if (out_sz) *out_sz = 0u;
        return E_NOTIMPL;
    }
    bool STDMETHODCALLTYPE AcquireExclusiveRawDeviceAccess(uint64_t) override { return true; }
    void STDMETHODCALLTYPE ReleaseExclusiveRawDeviceAccess() override {}

    GameInputKind Kind() const noexcept { return kind_; }

private:
    std::atomic<ULONG> ref_count_{1};
    GameInputKind kind_ = GameInputKindUnknown;
    GameInputDeviceInfo info_{};
    PfnXInputSetState set_rumble_fn_ = nullptr;
    std::atomic<std::uint64_t>* rumble_cnt_ = nullptr;
    std::atomic<float>* last_low_ = nullptr;
    std::atomic<float>* last_high_ = nullptr;
};

class GameInputReadingImpl final : public IGameInputReading {
public:
    GameInputReadingImpl(ReadingSnapshot snap, IGameInputDevice* dev) noexcept
        : snap_(std::move(snap)), dev_(dev) {
        if (dev_) dev_->AddRef();
    }
    ~GameInputReadingImpl() {
        if (dev_) {
            dev_->Release();
            dev_ = nullptr;
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInputReading)) {
            *ppvObj = static_cast<IGameInputReading*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }

    GameInputKind STDMETHODCALLTYPE GetInputKind() override { return snap_.kind; }
    uint64_t STDMETHODCALLTYPE GetSequenceNumber(GameInputKind) override { return snap_.seq; }
    uint64_t STDMETHODCALLTYPE GetTimestamp() override { return snap_.timestamp; }
    void STDMETHODCALLTYPE GetDevice(IGameInputDevice** device) override {
        if (!device) return;
        *device = dev_;
        if (dev_) dev_->AddRef();
    }
    bool STDMETHODCALLTYPE GetRawReport(IGameInputRawDeviceReport** report) override {
        if (report) *report = nullptr;
        return false;
    }
    uint32_t STDMETHODCALLTYPE GetControllerAxisCount() override { return 0u; }
    uint32_t STDMETHODCALLTYPE GetControllerAxisState(uint32_t, float*) override { return 0u; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonCount() override { return 0u; }
    uint32_t STDMETHODCALLTYPE GetControllerButtonState(uint32_t, bool*) override { return 0u; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchCount() override { return 0u; }
    uint32_t STDMETHODCALLTYPE GetControllerSwitchState(uint32_t, GameInputSwitchPosition*) override { return 0u; }

    uint32_t STDMETHODCALLTYPE GetKeyCount() override {
        return static_cast<uint32_t>(snap_.keys.size());
    }
    uint32_t STDMETHODCALLTYPE GetKeyState(uint32_t stateArrayCount, GameInputKeyState* stateArray) override {
        if (!stateArray || stateArrayCount == 0u || snap_.keys.empty()) return 0u;
        const uint32_t n = (std::min)(stateArrayCount, static_cast<uint32_t>(snap_.keys.size()));
        std::memcpy(stateArray, snap_.keys.data(), n * sizeof(GameInputKeyState));
        return n;
    }
    bool STDMETHODCALLTYPE GetMouseState(GameInputMouseState* state) override {
        if (!state || !(snap_.kind & GameInputKindMouse)) return false;
        *state = snap_.mouse;
        return true;
    }
    uint32_t STDMETHODCALLTYPE GetTouchCount() override { return 0u; }
    uint32_t STDMETHODCALLTYPE GetTouchState(uint32_t, GameInputTouchState*) override { return 0u; }
    bool STDMETHODCALLTYPE GetMotionState(GameInputMotionState* s) override {
        if (s) std::memset(s, 0, sizeof(*s));
        return false;
    }
    bool STDMETHODCALLTYPE GetArcadeStickState(GameInputArcadeStickState* s) override {
        if (s) std::memset(s, 0, sizeof(*s));
        return false;
    }
    bool STDMETHODCALLTYPE GetFlightStickState(GameInputFlightStickState* s) override {
        if (s) std::memset(s, 0, sizeof(*s));
        return false;
    }
    bool STDMETHODCALLTYPE GetGamepadState(GameInputGamepadState* state) override {
        if (!state || !(snap_.kind & (GameInputKindGamepad | GameInputKindUiNavigation))) return false;
        *state = snap_.gamepad;
        if (TraceInput()) {
            static std::atomic<unsigned> last{};
            const auto buttons = static_cast<unsigned>(state->buttons);
            if (last.exchange(buttons) != buttons)
                XSX_LOG_INFO("GameInput.dll", "Game read gamepad buttons=" + std::to_string(buttons));
        }
        return true;
    }
    bool STDMETHODCALLTYPE GetRacingWheelState(GameInputRacingWheelState* s) override {
        if (s) std::memset(s, 0, sizeof(*s));
        return false;
    }
    bool STDMETHODCALLTYPE GetUiNavigationState(GameInputUiNavigationState* s) override {
        if (!s || !(snap_.kind & (GameInputKindGamepad | GameInputKindUiNavigation))) return false;
        static constexpr struct { GameInputGamepadButtons pad; GameInputUiNavigationButtons ui; } mapping[]{
            {GameInputGamepadA, GameInputUiNavigationAccept}, {GameInputGamepadB, GameInputUiNavigationCancel},
            {GameInputGamepadX, GameInputUiNavigationContext1}, {GameInputGamepadY, GameInputUiNavigationContext2},
            {GameInputGamepadMenu, GameInputUiNavigationMenu}, {GameInputGamepadView, GameInputUiNavigationView},
            {GameInputGamepadDPadUp, GameInputUiNavigationUp}, {GameInputGamepadDPadDown, GameInputUiNavigationDown},
            {GameInputGamepadDPadLeft, GameInputUiNavigationLeft}, {GameInputGamepadDPadRight, GameInputUiNavigationRight},
            {GameInputGamepadLeftShoulder, GameInputUiNavigationPageLeft}, {GameInputGamepadRightShoulder, GameInputUiNavigationPageRight},
            {GameInputGamepadLeftThumbstick, GameInputUiNavigationContext3}, {GameInputGamepadRightThumbstick, GameInputUiNavigationContext4}
        };
        const auto& pad = snap_.gamepad;
        s->buttons = GameInputUiNavigationNone;
        for (const auto& button : mapping)
            if (pad.buttons & button.pad) s->buttons |= button.ui;
        constexpr float threshold = 0.5f;
        if (pad.leftThumbstickX < -threshold) s->buttons |= GameInputUiNavigationLeft;
        if (pad.leftThumbstickX > threshold) s->buttons |= GameInputUiNavigationRight;
        if (pad.leftThumbstickY < -threshold) s->buttons |= GameInputUiNavigationDown;
        if (pad.leftThumbstickY > threshold) s->buttons |= GameInputUiNavigationUp;
        if (pad.rightThumbstickX < -threshold) s->buttons |= GameInputUiNavigationScrollLeft;
        if (pad.rightThumbstickX > threshold) s->buttons |= GameInputUiNavigationScrollRight;
        if (pad.rightThumbstickY < -threshold) s->buttons |= GameInputUiNavigationScrollDown;
        if (pad.rightThumbstickY > threshold) s->buttons |= GameInputUiNavigationScrollUp;
        if (pad.leftTrigger > threshold) s->buttons |= GameInputUiNavigationPageUp;
        if (pad.rightTrigger > threshold) s->buttons |= GameInputUiNavigationPageDown;
        return true;
    }

    IGameInputDevice* Device() const noexcept { return dev_; }
    const ReadingSnapshot& Snapshot() const noexcept { return snap_; }

private:
    std::atomic<ULONG> ref_count_{1};
    ReadingSnapshot snap_;
    IGameInputDevice* dev_ = nullptr;
};

class GameInputDispatcherImpl final : public IGameInputDispatcher {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInputDispatcher)) {
            *ppvObj = static_cast<IGameInputDispatcher*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ref_.fetch_add(1u, std::memory_order_relaxed) + 1u; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = ref_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }
    bool STDMETHODCALLTYPE Dispatch(uint64_t) override { return false; }
    HRESULT STDMETHODCALLTYPE OpenWaitHandle(HANDLE* waitHandle) override {
        if (!waitHandle) return E_POINTER;
        *waitHandle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return *waitHandle ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }

private:
    std::atomic<ULONG> ref_{1};
};

class GameInputImpl final : public IGameInput, public xsx::input::IXsxGameInputTestControl {
public:
    GameInputImpl() noexcept {
        xinput_dll_ = LoadLibraryExW(L"XInput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!xinput_dll_) {
            xinput_dll_ = LoadLibraryExW(L"XInput9_1_0.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        }
        if (xinput_dll_) {
            xinput_get_ = reinterpret_cast<PfnXInputGetState>(GetProcAddress(xinput_dll_, "XInputGetState"));
            xinput_set_ = reinterpret_cast<PfnXInputSetState>(GetProcAddress(xinput_dll_, "XInputSetState"));
        }
        gamepad_dev_ = new GameInputDeviceImpl(
            static_cast<GameInputKind>(GameInputKindGamepad | GameInputKindController | GameInputKindUiNavigation),
            "XSX-GAMEPAD-0001", 0x045Eu, 0x0B12u, xinput_set_, &rumble_calls_, &last_low_rumble_, &last_high_rumble_);
        keyboard_dev_ = new GameInputDeviceImpl(
            GameInputKindKeyboard, "XSX-KEYBOARD-0001", 0x045Eu, 0x07F8u, nullptr, nullptr, nullptr, nullptr);
        mouse_dev_ = new GameInputDeviceImpl(
            GameInputKindMouse, "XSX-MOUSE-0001", 0x045Eu, 0x07FDu, nullptr, nullptr, nullptr, nullptr);
    }

    ~GameInputImpl() {
        if (gamepad_dev_) gamepad_dev_->Release();
        if (keyboard_dev_) keyboard_dev_->Release();
        if (mouse_dev_) mouse_dev_->Release();
        if (xinput_dll_) FreeLibrary(xinput_dll_);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObj) override {
        if (!ppvObj) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IGameInput)) {
            *ppvObj = static_cast<IGameInput*>(this);
            AddRef();
            return S_OK;
        }
        if (std::memcmp(&riid, &xsx::input::kIidXsxGameInputTestControl, sizeof(GUID)) == 0) {
            *ppvObj = static_cast<xsx::input::IXsxGameInputTestControl*>(this);
            AddRef();
            return S_OK;
        }
        *ppvObj = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return ref_count_.fetch_add(1u, std::memory_order_relaxed) + 1u;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG r = ref_count_.fetch_sub(1u, std::memory_order_acq_rel) - 1u;
        if (r == 0u) delete this;
        return r;
    }

    uint64_t STDMETHODCALLTYPE GetCurrentTimestamp() override { return NowMicroseconds(); }

    HRESULT STDMETHODCALLTYPE GetCurrentReading(GameInputKind inputKind,
                                                IGameInputDevice* device,
                                                IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;

        std::lock_guard lock(mutex_);
        auto* latest = PollDevicesLocked(inputKind, device);
        if (!latest) return GAMEINPUT_E_READING_NOT_FOUND;
        latest->AddRef();
        *reading = latest;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetNextReading(IGameInputReading* referenceReading, GameInputKind inputKind,
                                             IGameInputDevice* device, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (!referenceReading) return E_INVALIDARG;
        const auto seq = referenceReading->GetSequenceNumber(inputKind);
        std::lock_guard lock(mutex_);
        PollDevicesLocked(inputKind, device);
        for (const auto& record : history_) {
            if (record->Snapshot().seq > seq && Matches(record.Get(), inputKind, device)) {
                record->AddRef();
                *reading = record.Get();
                return S_OK;
            }
        }
        return GAMEINPUT_E_READING_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE GetPreviousReading(IGameInputReading* referenceReading, GameInputKind inputKind,
                                                 IGameInputDevice* device, IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (!referenceReading) return E_INVALIDARG;
        const auto seq = referenceReading->GetSequenceNumber(inputKind);
        std::lock_guard lock(mutex_);
        for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
            if ((*it)->Snapshot().seq < seq && Matches(it->Get(), inputKind, device)) {
                (*it)->AddRef();
                *reading = it->Get();
                return S_OK;
            }
        }
        return GAMEINPUT_E_READING_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE GetTemporalReading(uint64_t timestamp,
                                                 IGameInputDevice* device,
                                                 IGameInputReading** reading) override {
        (void)timestamp;
        return GetCurrentReading(static_cast<GameInputKind>(0x0FFFFFFFu), device, reading);
    }

    HRESULT STDMETHODCALLTYPE RegisterReadingCallback(IGameInputDevice*,
                                                      GameInputKind,
                                                      float,
                                                      void*,
                                                      GameInputReadingCallback,
                                                      GameInputCallbackToken* callbackToken) override {
        static std::atomic_flag seen{};
        if (TraceInput() && !seen.test_and_set()) XSX_LOG_INFO("GameInput.dll", "RegisterReadingCallback called");
        const auto tok = next_token_.fetch_add(1u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_tokens_.push_back(tok);
        }
        if (callbackToken) *callbackToken = tok;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RegisterDeviceCallback(IGameInputDevice* device,
                                                     GameInputKind inputKind,
                                                     GameInputDeviceStatus statusFilter,
                                                     GameInputEnumerationKind enumerationKind,
                                                     void* context,
                                                     GameInputDeviceCallback callbackFunc,
                                                     GameInputCallbackToken* callbackToken) override {
        const auto tok = next_token_.fetch_add(1u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_tokens_.push_back(tok);
        }
        if (callbackToken) *callbackToken = tok;

        if (callbackFunc && enumerationKind != GameInputNoEnumeration) {
            GameInputDeviceImpl* candidates[3] = {gamepad_dev_, keyboard_dev_, mouse_dev_};
            const uint64_t ts = NowMicroseconds();
            for (GameInputDeviceImpl* dev : candidates) {
                if (!dev) continue;
                if ((dev->GetDeviceStatus() & statusFilter) == 0 || (device && device != dev)) continue;
                if (inputKind != GameInputKindUnknown && (dev->Kind() & inputKind) == 0) continue;
                device_callbacks_fired_.fetch_add(1u, std::memory_order_relaxed);
                callbackFunc(tok, context, dev, ts, dev->GetDeviceStatus(), GameInputDeviceNoStatus);
            }
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RegisterSystemButtonCallback(IGameInputDevice*,
                                                           GameInputSystemButtons,
                                                           void*,
                                                           GameInputSystemButtonCallback,
                                                           GameInputCallbackToken* callbackToken) override {
        const auto tok = next_token_.fetch_add(1u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_tokens_.push_back(tok);
        }
        if (callbackToken) *callbackToken = tok;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE RegisterKeyboardLayoutCallback(IGameInputDevice*,
                                                             void*,
                                                             GameInputKeyboardLayoutCallback,
                                                             GameInputCallbackToken* callbackToken) override {
        const auto tok = next_token_.fetch_add(1u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            active_tokens_.push_back(tok);
        }
        if (callbackToken) *callbackToken = tok;
        return S_OK;
    }

    void STDMETHODCALLTYPE StopCallback(GameInputCallbackToken callbackToken) override {
        (void)callbackToken;
    }

    bool STDMETHODCALLTYPE UnregisterCallback(GameInputCallbackToken callbackToken, uint64_t) override {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = std::find(active_tokens_.begin(), active_tokens_.end(), callbackToken);
        if (it == active_tokens_.end()) return false;
        active_tokens_.erase(it);
        return true;
    }

    HRESULT STDMETHODCALLTYPE CreateDispatcher(IGameInputDispatcher** dispatcher) override {
        if (!dispatcher) return E_POINTER;
        *dispatcher = new GameInputDispatcherImpl();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE CreateAggregateDevice(GameInputKind inputKind, IGameInputDevice** device) override {
        if (!device) return E_POINTER;
        GameInputDeviceImpl* d = PickDevice(inputKind, nullptr);
        if (!d) d = gamepad_dev_;
        d->AddRef();
        *device = d;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE FindDeviceFromId(const APP_LOCAL_DEVICE_ID* value, IGameInputDevice** device) override {
        if (!device) return E_POINTER;
        *device = nullptr;
        if (!value) return E_INVALIDARG;
        GameInputDeviceImpl* candidates[3] = {gamepad_dev_, keyboard_dev_, mouse_dev_};
        for (GameInputDeviceImpl* d : candidates) {
            if (d && std::memcmp(d->GetDeviceInfo()->deviceId.value, value->value, sizeof(APP_LOCAL_DEVICE_ID)) == 0) {
                d->AddRef();
                *device = d;
                return S_OK;
            }
        }
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE FindDeviceFromObject(IUnknown* value, IGameInputDevice** device) override {
        if (!device) return E_POINTER;
        *device = nullptr;
        return value ? value->QueryInterface(__uuidof(IGameInputDevice), reinterpret_cast<void**>(device)) : E_INVALIDARG;
    }

    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformHandle(HANDLE, IGameInputDevice** device) override {
        if (device) *device = nullptr;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE FindDeviceFromPlatformString(LPCWSTR, IGameInputDevice** device) override {
        if (device) *device = nullptr;
        return GAMEINPUT_E_DEVICE_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE EnableOemDeviceSupport(uint16_t, uint16_t, uint8_t, uint8_t) override { return S_OK; }
    void STDMETHODCALLTYPE SetFocusPolicy(GameInputFocusPolicy) override {}

    // --- IXsxGameInputTestControl ---
    HRESULT STDMETHODCALLTYPE InjectGamepadState(const GameInputGamepadState* state) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state) {
            has_syn_gamepad_ = true;
            syn_gamepad_ = *state;
        } else {
            has_syn_gamepad_ = false;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE InjectKeyState(std::uint32_t count, const GameInputKeyState* keys) override {
        std::lock_guard<std::mutex> lock(mutex_);
        has_syn_keys_ = true;
        if (keys && count > 0u) {
            syn_keys_.assign(keys, keys + count);
        } else {
            syn_keys_.clear();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE InjectMouseState(const GameInputMouseState* state) override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state) {
            has_syn_mouse_ = true;
            syn_mouse_ = *state;
        } else {
            has_syn_mouse_ = false;
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ClearSyntheticInputs() override {
        std::lock_guard<std::mutex> lock(mutex_);
        has_syn_gamepad_ = false;
        has_syn_keys_ = false;
        has_syn_mouse_ = false;
        syn_keys_.clear();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetTelemetry(xsx::input::XsxGameInputTelemetry* out) override {
        if (!out) return E_POINTER;
        out->readings_created = readings_created_.load(std::memory_order_relaxed);
        out->device_callbacks_fired = device_callbacks_fired_.load(std::memory_order_relaxed);
        out->rumble_calls = rumble_calls_.load(std::memory_order_relaxed);
        out->last_low_rumble = last_low_rumble_.load(std::memory_order_relaxed);
        out->last_high_rumble = last_high_rumble_.load(std::memory_order_relaxed);
        out->xinput_loaded = (xinput_get_ != nullptr) ? 1u : 0u;
        return S_OK;
    }

private:
    GameInputDeviceImpl* PickDevice(GameInputKind kind, IGameInputDevice* explicit_dev) noexcept {
        if (explicit_dev) return static_cast<GameInputDeviceImpl*>(explicit_dev);
        if (kind & GameInputKindKeyboard) return keyboard_dev_;
        if (kind & GameInputKindMouse) return mouse_dev_;
        return gamepad_dev_;
    }

    static bool Matches(GameInputReadingImpl* record, GameInputKind kind, IGameInputDevice* device) {
        return (!device || record->Device() == device) &&
               (kind == GameInputKindUnknown || (kind & record->Snapshot().kind) != 0);
    }

    GameInputReadingImpl* PollDevicesLocked(GameInputKind filter, IGameInputDevice* device) {
        GameInputReadingImpl* newest = nullptr;
        const std::array devices{keyboard_dev_, mouse_dev_, gamepad_dev_};
        for (size_t i = 0; i < devices.size(); ++i) {
            const auto* source = devices[i];
            const auto kind = source->Kind();
            if ((device && device != source) || (filter != GameInputKindUnknown && !(kind & filter))) continue;
            auto snap = CaptureSnapshotLocked(kind);
            auto& latest = latest_[i];
            if (!latest || !SameInput(latest->Snapshot(), snap)) {
                snap.seq = ++next_seq_;
                snap.timestamp = NowMicroseconds();
                while (!history_.empty() && snap.timestamp - history_.front()->Snapshot().timestamp > 500000)
                    history_.pop_front();
                latest.Attach(new GameInputReadingImpl(std::move(snap), devices[i]));
                history_.push_back(latest);
                readings_created_.fetch_add(1u, std::memory_order_relaxed);
            }
            if (!newest || latest->Snapshot().seq > newest->Snapshot().seq) newest = latest.Get();
        }
        return newest;
    }

    ReadingSnapshot CaptureSnapshotLocked(GameInputKind eff) noexcept {
        ReadingSnapshot snap{};
        snap.kind = eff;
        const bool use_syn_gp = has_syn_gamepad_;
        const bool use_syn_kb = has_syn_keys_;
        const bool use_syn_ms = has_syn_mouse_;
        if ((eff & GameInputKindGamepad) && use_syn_gp) snap.gamepad = syn_gamepad_;
        if ((eff & GameInputKindKeyboard) && use_syn_kb) snap.keys = syn_keys_;
        if ((eff & GameInputKindMouse) && use_syn_ms) snap.mouse = syn_mouse_;

        if (!use_syn_gp && (eff & (GameInputKindGamepad | GameInputKindUiNavigation)) && xinput_get_) {
            XINPUT_STATE xs{};
            if (xinput_get_(0u, &xs) == ERROR_SUCCESS) {
                std::uint32_t btns = 0u;
                const WORD w = xs.Gamepad.wButtons;
                if (w & XINPUT_GAMEPAD_A) btns |= GameInputGamepadA;
                if (w & XINPUT_GAMEPAD_B) btns |= GameInputGamepadB;
                if (w & XINPUT_GAMEPAD_X) btns |= GameInputGamepadX;
                if (w & XINPUT_GAMEPAD_Y) btns |= GameInputGamepadY;
                if (w & XINPUT_GAMEPAD_START) btns |= GameInputGamepadMenu;
                if (w & XINPUT_GAMEPAD_BACK) btns |= GameInputGamepadView;
                if (w & XINPUT_GAMEPAD_DPAD_UP) btns |= GameInputGamepadDPadUp;
                if (w & XINPUT_GAMEPAD_DPAD_DOWN) btns |= GameInputGamepadDPadDown;
                if (w & XINPUT_GAMEPAD_DPAD_LEFT) btns |= GameInputGamepadDPadLeft;
                if (w & XINPUT_GAMEPAD_DPAD_RIGHT) btns |= GameInputGamepadDPadRight;
                if (w & XINPUT_GAMEPAD_LEFT_SHOULDER) btns |= GameInputGamepadLeftShoulder;
                if (w & XINPUT_GAMEPAD_RIGHT_SHOULDER) btns |= GameInputGamepadRightShoulder;
                if (w & XINPUT_GAMEPAD_LEFT_THUMB) btns |= GameInputGamepadLeftThumbstick;
                if (w & XINPUT_GAMEPAD_RIGHT_THUMB) btns |= GameInputGamepadRightThumbstick;
                snap.gamepad.buttons = static_cast<GameInputGamepadButtons>(btns);
                snap.gamepad.leftTrigger = static_cast<float>(xs.Gamepad.bLeftTrigger) / 255.0f;
                snap.gamepad.rightTrigger = static_cast<float>(xs.Gamepad.bRightTrigger) / 255.0f;
                auto norm_axis = [](SHORT v) noexcept { return (v < 0) ? (static_cast<float>(v) / 32768.0f) : (static_cast<float>(v) / 32767.0f); };
                snap.gamepad.leftThumbstickX = norm_axis(xs.Gamepad.sThumbLX);
                snap.gamepad.leftThumbstickY = norm_axis(xs.Gamepad.sThumbLY);
                snap.gamepad.rightThumbstickX = norm_axis(xs.Gamepad.sThumbRX);
                snap.gamepad.rightThumbstickY = norm_axis(xs.Gamepad.sThumbRY);
            }
        }

        if (!use_syn_gp && (eff & (GameInputKindGamepad | GameInputKindUiNavigation))) {
            snap.gamepad.buttons = static_cast<GameInputGamepadButtons>(
                snap.gamepad.buttons | g_window_buttons.load(std::memory_order_relaxed) | AutoConfirmButtons());
        }

        if (!use_syn_kb && (eff & GameInputKindKeyboard)) {
            for (UINT vk = 0x08u; vk <= 0xFEu; ++vk) {
                if ((GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0) {
                    GameInputKeyState ks{};
                    ks.virtualKey = static_cast<std::uint8_t>(vk);
                    ks.scanCode = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
                    ks.codePoint = (vk >= 'A' && vk <= 'Z') ? vk : 0u;
                    snap.keys.push_back(ks);
                }
            }
        }

        if (!use_syn_ms && (eff & GameInputKindMouse)) {
            POINT pt{};
            if (GetCursorPos(&pt)) {
                snap.mouse.positionX = pt.x;
                snap.mouse.positionY = pt.y;
            }
            std::uint32_t mb = 0u;
            if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) mb |= GameInputMouseLeftButton;
            if (GetAsyncKeyState(VK_RBUTTON) & 0x8000) mb |= GameInputMouseRightButton;
            if (GetAsyncKeyState(VK_MBUTTON) & 0x8000) mb |= GameInputMouseMiddleButton;
            snap.mouse.buttons = static_cast<GameInputMouseButtons>(mb);
        }
        return snap;
    }

    std::atomic<ULONG> ref_count_{1};
    HMODULE xinput_dll_ = nullptr;
    PfnXInputGetState xinput_get_ = nullptr;
    PfnXInputSetState xinput_set_ = nullptr;

    GameInputDeviceImpl* gamepad_dev_ = nullptr;
    GameInputDeviceImpl* keyboard_dev_ = nullptr;
    GameInputDeviceImpl* mouse_dev_ = nullptr;

    std::mutex mutex_;
    std::uint64_t next_seq_ = 0u;
    std::array<Microsoft::WRL::ComPtr<GameInputReadingImpl>, 3> latest_{};
    std::deque<Microsoft::WRL::ComPtr<GameInputReadingImpl>> history_;
    std::vector<GameInputCallbackToken> active_tokens_;

    bool has_syn_gamepad_ = false;
    GameInputGamepadState syn_gamepad_{};
    bool has_syn_keys_ = false;
    std::vector<GameInputKeyState> syn_keys_;
    bool has_syn_mouse_ = false;
    GameInputMouseState syn_mouse_{};

    std::atomic<std::uint64_t> next_token_{1u};
    std::atomic<std::uint64_t> readings_created_{0u};
    std::atomic<std::uint64_t> device_callbacks_fired_{0u};
    std::atomic<std::uint64_t> rumble_calls_{0u};
    std::atomic<float> last_low_rumble_{0.0f};
    std::atomic<float> last_high_rumble_{0.0f};
};

} // namespace

// Only the emulated title window forwards these messages. A foreground change
// clears its held keys, independently of the physical XInput controller.
extern "C" void WINAPI XsxWindowGamepadMessage(UINT message, WPARAM key) {
    if (message == WM_KILLFOCUS || message == WM_DESTROY) {
        g_window_buttons.store(0, std::memory_order_relaxed);
        return;
    }
    if (message != WM_KEYDOWN && message != WM_KEYUP) return;
    std::uint32_t bit = 0;
    switch (key) {
        case VK_RETURN: bit = GameInputGamepadA; break;
        case VK_ESCAPE: bit = GameInputGamepadB; break;
        case 'X': bit = GameInputGamepadX; break;
        case 'Y': bit = GameInputGamepadY; break;
        case VK_TAB: bit = GameInputGamepadView; break;
        case VK_SPACE: bit = GameInputGamepadMenu; break;
        case VK_UP: bit = GameInputGamepadDPadUp; break;
        case VK_DOWN: bit = GameInputGamepadDPadDown; break;
        case VK_LEFT: bit = GameInputGamepadDPadLeft; break;
        case VK_RIGHT: bit = GameInputGamepadDPadRight; break;
        default: return;
    }
    if (TraceInput()) {
        char msg[96]{};
        std::snprintf(msg, sizeof(msg), "Window gamepad button 0x%x %s", bit, message == WM_KEYDOWN ? "down" : "up");
        XSX_LOG_INFO("GameInput.dll", msg);
    }
    if (message == WM_KEYDOWN) g_window_buttons.fetch_or(bit, std::memory_order_relaxed);
    else g_window_buttons.fetch_and(~bit, std::memory_order_relaxed);
}

extern "C" HRESULT STDAPICALLTYPE GameInputCreate(IGameInput** game_input_out) {
    if (!game_input_out) return E_POINTER;
    auto* impl = new GameInputImpl();
    *game_input_out = static_cast<IGameInput*>(impl);
    XSX_LOG_INFO("GameInput.dll", "GameInputCreate initialized IGameInput COM interface");
    return S_OK;
}
