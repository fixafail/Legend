// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

// C++ exception boundary guard for AMD FidelityFX / DittoSR runtime DLL calls.
//
// AMD's `amd_fidelityfx_framegeneration_dx12.dll` and `amd_fidelityfx_upscaler_dx12.dll`
// use an internal `ThrowIfFailed` helper that throws a C++ `int` (`throw 1;`, MSVC
// exception 0xE06D7363) when a D3D12 call such as `CreateCommittedResource` fails
// (for example with DXGI_ERROR_DEVICE_REMOVED / 0x887A0005 or E_OUTOFMEMORY), and
// let that exception escape `extern "C"` entry points like `ffxCreateContext`.
//
// Unwinding a foreign C++ exception across Rust's `extern "C"` boundary aborts the
// process immediately ("panic in a function that cannot unwind") before the layer
// can query `ID3D12Device::GetDeviceRemovedReason()` or DRED breadcrumbs.
//
// These thin `extern "C"` trampolines catch C++ exceptions on the C++ side and
// return `FFX_API_RETURN_ERROR` (1) together with the caught kind/code so Rust can
// log the exact hardware/DRED state and fail or fall back cleanly.

#include <cstdint>
#include <exception>

namespace {

constexpr uint32_t FFX_RETURN_ERROR = 1;

constexpr uint32_t CAUGHT_NONE = 0;
constexpr uint32_t CAUGHT_INT = 1;
constexpr uint32_t CAUGHT_STD_EXCEPTION = 2;
constexpr uint32_t CAUGHT_UNKNOWN = 3;

inline void write_caught(uint32_t* out_kind, int32_t* out_code, uint32_t kind, int32_t code) noexcept {
    if (out_kind != nullptr) {
        *out_kind = kind;
    }
    if (out_code != nullptr) {
        *out_code = code;
    }
}

template <typename Fn>
uint32_t invoke_guarded(Fn&& fn, uint32_t* out_kind, int32_t* out_code) noexcept {
    write_caught(out_kind, out_code, CAUGHT_NONE, 0);
    try {
        return fn();
    } catch (int code) {
        write_caught(out_kind, out_code, CAUGHT_INT, static_cast<int32_t>(code));
        return FFX_RETURN_ERROR;
    } catch (const std::exception&) {
        write_caught(out_kind, out_code, CAUGHT_STD_EXCEPTION, 0);
        return FFX_RETURN_ERROR;
    } catch (...) {
        write_caught(out_kind, out_code, CAUGHT_UNKNOWN, 0);
        return FFX_RETURN_ERROR;
    }
}

using FfxCreateFn = uint32_t (*)(void**, void*, const void*);
using FfxDestroyFn = uint32_t (*)(void**, const void*);
using FfxConfigureFn = uint32_t (*)(void**, const void*);
using FfxQueryFn = uint32_t (*)(void**, void*);
using FfxDispatchFn = uint32_t (*)(void**, const void*);

} // namespace

extern "C" {

uint32_t larp_ffx_create(
    FfxCreateFn fn,
    void** context,
    void* desc,
    const void* alloc,
    uint32_t* out_caught_kind,
    int32_t* out_caught_code
) noexcept {
    if (fn == nullptr) {
        write_caught(out_caught_kind, out_caught_code, CAUGHT_NONE, 0);
        return FFX_RETURN_ERROR;
    }
    return invoke_guarded([&]() { return fn(context, desc, alloc); }, out_caught_kind, out_caught_code);
}

uint32_t larp_ffx_destroy(
    FfxDestroyFn fn,
    void** context,
    const void* alloc,
    uint32_t* out_caught_kind,
    int32_t* out_caught_code
) noexcept {
    if (fn == nullptr) {
        write_caught(out_caught_kind, out_caught_code, CAUGHT_NONE, 0);
        return FFX_RETURN_ERROR;
    }
    return invoke_guarded([&]() { return fn(context, alloc); }, out_caught_kind, out_caught_code);
}

uint32_t larp_ffx_configure(
    FfxConfigureFn fn,
    void** context,
    const void* desc,
    uint32_t* out_caught_kind,
    int32_t* out_caught_code
) noexcept {
    if (fn == nullptr) {
        write_caught(out_caught_kind, out_caught_code, CAUGHT_NONE, 0);
        return FFX_RETURN_ERROR;
    }
    return invoke_guarded([&]() { return fn(context, desc); }, out_caught_kind, out_caught_code);
}

uint32_t larp_ffx_query(
    FfxQueryFn fn,
    void** context,
    void* desc,
    uint32_t* out_caught_kind,
    int32_t* out_caught_code
) noexcept {
    if (fn == nullptr) {
        write_caught(out_caught_kind, out_caught_code, CAUGHT_NONE, 0);
        return FFX_RETURN_ERROR;
    }
    return invoke_guarded([&]() { return fn(context, desc); }, out_caught_kind, out_caught_code);
}

uint32_t larp_ffx_dispatch(
    FfxDispatchFn fn,
    void** context,
    const void* desc,
    uint32_t* out_caught_kind,
    int32_t* out_caught_code
) noexcept {
    if (fn == nullptr) {
        write_caught(out_caught_kind, out_caught_code, CAUGHT_NONE, 0);
        return FFX_RETURN_ERROR;
    }
    return invoke_guarded([&]() { return fn(context, desc); }, out_caught_kind, out_caught_code);
}

// Unit-test helpers mirroring AMD FidelityFX's `ThrowIfFailed` (`throw 1;`).
uint32_t larp_ffx_test_throw_int(void**, void*, const void*) {
    throw 1;
}

uint32_t larp_ffx_test_throw_std(void**, void*, const void*) {
    throw std::exception();
}

} // extern "C"
