#include "shims/gameinput/gameinput_types.h"
#include "common/logger.h"

#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>

namespace {

static_assert(offsetof(GameInputDeviceInfo, deviceId) == 0x20u, "APP_LOCAL_DEVICE_ID must sit at +0x20");
static_assert(sizeof(GameInputKeyState) == 12u, "GameInputKeyState must be 12 bytes");
static_assert(sizeof(GameInputGamepadState) == 28u, "GameInputGamepadState must be 28 bytes");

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

struct ReadingSnapshot {
    std::uint64_t seq = 0;
    std::uint64_t timestamp = 0;
    GameInputKind kind = GameInputKindUnknown;
    GameInputGamepadState gamepad{};
    std::vector<GameInputKeyState> keys;
    GameInputMouseState mouse{};
};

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
    GameInputDeviceStatus STDMETHODCALLTYPE GetDeviceStatus() override { return GameInputDeviceConnected; }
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
        return true;
    }
    bool STDMETHODCALLTYPE GetRacingWheelState(GameInputRacingWheelState* s) override {
        if (s) std::memset(s, 0, sizeof(*s));
        return false;
    }
    bool STDMETHODCALLTYPE GetUiNavigationState(GameInputUiNavigationState* s) override {
        if (!s) return false;
        std::memset(s, 0, sizeof(*s));
        if (snap_.gamepad.buttons & GameInputGamepadA) s->buttons = static_cast<GameInputUiNavigationButtons>(s->buttons | GameInputUiNavigationAccept);
        if (snap_.gamepad.buttons & GameInputGamepadB) s->buttons = static_cast<GameInputUiNavigationButtons>(s->buttons | GameInputUiNavigationCancel);
        return true;
    }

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

        ReadingSnapshot snap = CaptureSnapshot(inputKind, device);
        std::lock_guard<std::mutex> lock(mutex_);
        snap.seq = ++next_seq_;
        snap.timestamp = NowMicroseconds();
        history_.push_back(snap);
        if (history_.size() > 64u) history_.pop_front();

        GameInputDeviceImpl* target_dev = PickDevice(snap.kind, device);
        auto* impl = new GameInputReadingImpl(std::move(snap), target_dev);
        *reading = impl;
        readings_created_.fetch_add(1u, std::memory_order_relaxed);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetNextReading(IGameInputReading* referenceReading,
                                             GameInputKind inputKind,
                                             IGameInputDevice* device,
                                             IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (!referenceReading) return E_INVALIDARG;

        const uint64_t ref_seq = referenceReading->GetSequenceNumber(inputKind);
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& s : history_) {
            GameInputDeviceImpl* snap_dev = PickDevice(s.kind, nullptr);
            if (s.seq > ref_seq &&
                (inputKind == GameInputKindUnknown || (s.kind & inputKind) != 0) &&
                (!device || snap_dev == device)) {
                *reading = new GameInputReadingImpl(s, PickDevice(s.kind, device));
                readings_created_.fetch_add(1u, std::memory_order_relaxed);
                return S_OK;
            }
        }
        return GAMEINPUT_E_READING_NOT_FOUND;
    }

    HRESULT STDMETHODCALLTYPE GetPreviousReading(IGameInputReading* referenceReading,
                                                 GameInputKind inputKind,
                                                 IGameInputDevice* device,
                                                 IGameInputReading** reading) override {
        if (!reading) return E_POINTER;
        *reading = nullptr;
        if (!referenceReading) return E_INVALIDARG;

        const uint64_t ref_seq = referenceReading->GetSequenceNumber(inputKind);
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = history_.rbegin(); it != history_.rend(); ++it) {
            GameInputDeviceImpl* snap_dev = PickDevice(it->kind, nullptr);
            if (it->seq < ref_seq &&
                (inputKind == GameInputKindUnknown || (it->kind & inputKind) != 0) &&
                (!device || snap_dev == device)) {
                *reading = new GameInputReadingImpl(*it, PickDevice(it->kind, device));
                readings_created_.fetch_add(1u, std::memory_order_relaxed);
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

        if (callbackFunc && enumerationKind != GameInputNoEnumeration &&
            (statusFilter & GameInputDeviceConnected) != 0) {
            GameInputDeviceImpl* candidates[3] = {gamepad_dev_, keyboard_dev_, mouse_dev_};
            const uint64_t ts = NowMicroseconds();
            for (GameInputDeviceImpl* dev : candidates) {
                if (!dev) continue;
                if (device && device != dev) continue;
                if (inputKind != GameInputKindUnknown && (dev->Kind() & inputKind) == 0) continue;
                device_callbacks_fired_.fetch_add(1u, std::memory_order_relaxed);
                callbackFunc(tok, context, dev, ts, GameInputDeviceConnected, GameInputDeviceNoStatus);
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

    ReadingSnapshot CaptureSnapshot(GameInputKind req_kind, IGameInputDevice* dev) noexcept {
        ReadingSnapshot snap{};
        GameInputKind eff = req_kind;
        if (eff == GameInputKindUnknown || static_cast<std::uint32_t>(eff) == 0x0FFFFFFFu) {
            eff = dev ? static_cast<GameInputDeviceImpl*>(dev)->Kind() : GameInputKindGamepad;
        }
        snap.kind = eff;

        bool use_syn_gp = false, use_syn_kb = false, use_syn_ms = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (has_syn_gamepad_) { use_syn_gp = true; snap.gamepad = syn_gamepad_; }
            if (has_syn_keys_) { use_syn_kb = true; snap.keys = syn_keys_; }
            if (has_syn_mouse_) { use_syn_ms = true; snap.mouse = syn_mouse_; }
        }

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
    std::deque<ReadingSnapshot> history_;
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

extern "C" HRESULT STDAPICALLTYPE GameInputCreate(IGameInput** game_input_out) {
    if (!game_input_out) return E_POINTER;
    auto* impl = new GameInputImpl();
    *game_input_out = static_cast<IGameInput*>(impl);
    XSX_LOG_INFO("GameInput.dll", "GameInputCreate initialized IGameInput COM interface");
    return S_OK;
}
