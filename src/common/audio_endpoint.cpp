#include "common/audio_endpoint.h"
#include <spatialaudioclient.h>
#include <wrl.h>
#include <cwchar>

namespace xsx::audio {
namespace {
using namespace Microsoft::WRL;
template<class I> using Interface = RuntimeClass<RuntimeClassFlags<ClassicCom>, I>;
constexpr wchar_t kEndpointId[] = L"xsx:render:software";
constexpr HRESULT kNotFound = HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

class SoftwareEndpoint final : public Interface<IMMDevice> {
public:
    HRESULT STDMETHODCALLTYPE Activate(REFIID iid, DWORD, PROPVARIANT*, void** out) override {
        return CreateSoftwareSpatialClient(iid, out);
    }
    HRESULT STDMETHODCALLTYPE OpenPropertyStore(DWORD, IPropertyStore** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE GetId(LPWSTR* out) override {
        if (!out) return E_POINTER;
        *out = static_cast<wchar_t*>(CoTaskMemAlloc(sizeof(kEndpointId)));
        if (!*out) return E_OUTOFMEMORY;
        std::memcpy(*out, kEndpointId, sizeof(kEndpointId));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetState(DWORD* state) override {
        if (!state) return E_POINTER;
        *state = DEVICE_STATE_ACTIVE;
        return S_OK;
    }
};

class WithSoftwareEndpoint final : public Interface<IMMDeviceCollection> {
public:
    WithSoftwareEndpoint(IMMDeviceCollection* devices, UINT count) : devices_(devices), count_(count) {}
    HRESULT STDMETHODCALLTYPE GetCount(UINT* count) override {
        if (!count) return E_POINTER;
        *count = count_ + 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Item(UINT index, IMMDevice** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (index < count_) return devices_->Item(index, out);
        return index == count_ ? CreateSoftwareAudioEndpoint(out) : E_INVALIDARG;
    }
private:
    ComPtr<IMMDeviceCollection> devices_;
    UINT count_;
};

class AudioEnumerator final : public Interface<IMMDeviceEnumerator> {
public:
    explicit AudioEnumerator(IMMDeviceEnumerator* native) : native_(native) {}
    HRESULT STDMETHODCALLTYPE EnumAudioEndpoints(EDataFlow flow, DWORD mask, IMMDeviceCollection** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        ComPtr<IMMDeviceCollection> devices;
        HRESULT hr = native_->EnumAudioEndpoints(flow, mask, &devices);
        if (FAILED(hr)) return hr;
        if (flow == eCapture || !(mask & DEVICE_STATE_ACTIVE)) return devices.CopyTo(out);
        UINT count = 0;
        if (FAILED(hr = devices->GetCount(&count))) return hr;
        if (count) {
            if (flow == eRender && mask == DEVICE_STATE_ACTIVE) return devices.CopyTo(out);
            ComPtr<IMMDeviceCollection> render;
            UINT active = 0;
            if (FAILED(hr = native_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &render)) ||
                FAILED(hr = render->GetCount(&active))) return hr;
            if (active) return devices.CopyTo(out);
        }
        auto list = Make<WithSoftwareEndpoint>(devices.Get(), count);
        return list ? list.CopyTo(out) : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE GetDefaultAudioEndpoint(EDataFlow flow, ERole role, IMMDevice** out) override {
        if (!out) return E_POINTER;
        HRESULT hr = native_->GetDefaultAudioEndpoint(flow, role, out);
        if (hr == kNotFound && flow == eRender) {
            // Systems with active endpoints can lack a default for a particular role.
            ComPtr<IMMDeviceCollection> active;
            UINT count = 0;
            hr = native_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &active);
            if (FAILED(hr) || FAILED(hr = active->GetCount(&count))) return hr;
            return count ? active->Item(0, out) : CreateSoftwareAudioEndpoint(out);
        }
        return hr;
    }
    HRESULT STDMETHODCALLTYPE GetDevice(LPCWSTR id, IMMDevice** out) override {
        if (id && std::wcscmp(id, kEndpointId) == 0) return CreateSoftwareAudioEndpoint(out);
        return native_->GetDevice(id, out);
    }
    HRESULT STDMETHODCALLTYPE RegisterEndpointNotificationCallback(IMMNotificationClient* client) override {
        return native_->RegisterEndpointNotificationCallback(client);
    }
    HRESULT STDMETHODCALLTYPE UnregisterEndpointNotificationCallback(IMMNotificationClient* client) override {
        return native_->UnregisterEndpointNotificationCallback(client);
    }
private:
    ComPtr<IMMDeviceEnumerator> native_;
};
} // namespace

HRESULT CreateSoftwareAudioEndpoint(IMMDevice** out) noexcept {
    if (!out) return E_POINTER;
    *out = nullptr;
    auto device = Microsoft::WRL::Make<SoftwareEndpoint>();
    return device ? device.CopyTo(out) : E_OUTOFMEMORY;
}

HRESULT WINAPI AudioCoCreateInstance(REFCLSID clsid, IUnknown* outer, DWORD context, REFIID iid, void** out) {
    if (clsid != __uuidof(MMDeviceEnumerator) || outer ||
        (iid != __uuidof(IMMDeviceEnumerator) && iid != __uuidof(IUnknown)))
        return CoCreateInstance(clsid, outer, context, iid, out);
    if (!out) return E_POINTER;
    *out = nullptr;
    Microsoft::WRL::ComPtr<IMMDeviceEnumerator> native;
    const HRESULT hr = CoCreateInstance(clsid, nullptr, context, IID_PPV_ARGS(native.GetAddressOf()));
    if (FAILED(hr)) return hr;
    auto result = Microsoft::WRL::Make<AudioEnumerator>(native.Get());
    return result ? result->QueryInterface(iid, out) : E_OUTOFMEMORY;
}
} // namespace xsx::audio
