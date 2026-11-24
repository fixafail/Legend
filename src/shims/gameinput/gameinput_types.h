#pragma once

#include <windows.h>
#include <GameInput.h>

#include <cstdint>

namespace xsx::input {

// {7A9C3E10-4B21-4E88-9D33-112233445566}
inline constexpr GUID kIidXsxGameInputTestControl = {
    0x7A9C3E10u, 0x4B21u, 0x4E88u, {0x9Du, 0x33u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u, 0x66u}};

struct XsxGameInputTelemetry {
    std::uint64_t readings_created;
    std::uint64_t device_callbacks_fired;
    std::uint64_t rumble_calls;
    float last_low_rumble;
    float last_high_rumble;
    std::uint32_t xinput_loaded;
};

struct IXsxGameInputTestControl : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE InjectGamepadState(const GameInputGamepadState* state) = 0;
    virtual HRESULT STDMETHODCALLTYPE InjectKeyState(std::uint32_t count, const GameInputKeyState* keys) = 0;
    virtual HRESULT STDMETHODCALLTYPE InjectMouseState(const GameInputMouseState* state) = 0;
    virtual HRESULT STDMETHODCALLTYPE ClearSyntheticInputs() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTelemetry(XsxGameInputTelemetry* out) = 0;
};

} // namespace xsx::input
