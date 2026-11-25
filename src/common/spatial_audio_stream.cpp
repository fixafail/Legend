#include "common/audio_endpoint.h"
#include "common/audio_engine.h"

#include <audioclient.h>
#include <spatialaudioclient.h>
#include <wrl.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>

namespace xsx::audio {
namespace {
using namespace Microsoft::WRL;
constexpr UINT kPeriodMs = 10;
constexpr UINT kFrames = 48000 * kPeriodMs / 1000;
constexpr WAVEFORMATEX kMono{WAVE_FORMAT_IEEE_FLOAT, 1, 48000, 192000, 4, 32, 0};
constexpr unsigned kStaticMask = (1u << 20) - 2;
constexpr unsigned kSpeakers = 20;

bool Supported(const WAVEFORMATEX* fmt) noexcept {
    return fmt && fmt->wFormatTag == kMono.wFormatTag && fmt->nChannels == 1 && fmt->nSamplesPerSec == 48000 &&
           fmt->wBitsPerSample == 32 && fmt->nBlockAlign == 4 && fmt->nAvgBytesPerSec == kMono.nAvgBytesPerSec;
}

struct Position { float x, y, z; };
// Front, rear, height and stereo channels in the listener's coordinate system.
constexpr std::array<Position, kSpeakers> kPositions{{
    {}, {-.707f,0,-.707f}, {.707f,0,-.707f}, {0,0,-1}, {0,0,0}, {-1,0,0}, {1,0,0},
    {-.707f,0,.707f}, {.707f,0,.707f}, {-.58f,.58f,-.58f}, {.58f,.58f,-.58f},
    {-.58f,.58f,.58f}, {.58f,.58f,.58f}, {-.58f,-.58f,-.58f}, {.58f,-.58f,-.58f},
    {-.58f,-.58f,.58f}, {.58f,-.58f,.58f}, {0,0,1}, {-1,0,0}, {1,0,0}
}};

class Formats final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IAudioFormatEnumerator> {
public:
    HRESULT STDMETHODCALLTYPE GetCount(UINT32* count) override {
        if (!count) return E_POINTER;
        *count = 1;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFormat(UINT32 index, WAVEFORMATEX** fmt) override {
        if (!fmt) return E_POINTER;
        *fmt = nullptr;
        if (index) return E_INVALIDARG;
        *fmt = static_cast<WAVEFORMATEX*>(CoTaskMemAlloc(sizeof(kMono)));
        if (!*fmt) return E_OUTOFMEMORY;
        **fmt = kMono;
        return S_OK;
    }
};

struct Channel {
    std::array<float, kFrames> samples{};
    float volume = 1;
    UINT frames = kFrames;
    bool active = true;
    bool ending = false;
    bool written = false;
};

struct StreamState {
    std::mutex mutex;
    bool alive = true;
    bool started = false;
    bool updating = false;
    std::array<std::weak_ptr<Channel>, kSpeakers> channels;
};

class SpatialObject final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
        ChainInterfaces<ISpatialAudioObject, ISpatialAudioObjectBase>> {
public:
    SpatialObject(std::shared_ptr<StreamState> state, std::shared_ptr<Channel> channel, AudioObjectType type)
        : state_(std::move(state)), channel_(std::move(channel)), type_(type) {}
    HRESULT STDMETHODCALLTYPE GetBuffer(BYTE** buffer, UINT32* bytes) override {
        if (!buffer || !bytes) return E_POINTER;
        *buffer = nullptr;
        *bytes = 0;
        std::lock_guard lock(state_->mutex);
        if (!state_->alive || !channel_->active) return SPTLAUDCLNT_E_DESTROYED;
        if (!state_->updating) return SPTLAUDCLNT_E_OUT_OF_ORDER;
        if (!channel_->written) channel_->samples.fill(0);
        channel_->written = true;
        *buffer = reinterpret_cast<BYTE*>(channel_->samples.data());
        *bytes = static_cast<UINT>(sizeof(channel_->samples));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetEndOfStream(UINT32 frames) override {
        std::lock_guard lock(state_->mutex);
        if (!state_->updating) return SPTLAUDCLNT_E_OUT_OF_ORDER;
        if (frames > kFrames) return E_INVALIDARG;
        channel_->ending = true;
        channel_->frames = frames;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsActive(BOOL* active) override {
        if (!active) return E_POINTER;
        std::lock_guard lock(state_->mutex);
        *active = state_->alive && channel_->active;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetAudioObjectType(AudioObjectType* type) override {
        if (!type) return E_POINTER;
        *type = type_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetPosition(float, float, float) override { return SPTLAUDCLNT_E_PROPERTY_NOT_SUPPORTED; }
    HRESULT STDMETHODCALLTYPE SetVolume(float volume) override {
        if (!std::isfinite(volume) || volume < 0 || volume > 1) return E_INVALIDARG;
        std::lock_guard lock(state_->mutex);
        channel_->volume = volume;
        return S_OK;
    }
private:
    std::shared_ptr<StreamState> state_;
    std::shared_ptr<Channel> channel_;
    AudioObjectType type_;
};

class RenderStream final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
        ChainInterfaces<ISpatialAudioObjectRenderStream, ISpatialAudioObjectRenderStreamBase>> {
public:
    HRESULT Initialize(const SpatialAudioObjectRenderStreamActivationParams& p) {
        state_ = std::make_shared<StreamState>();
        mask_ = static_cast<unsigned>(p.StaticObjectTypeMask);
        if (!DuplicateHandle(GetCurrentProcess(), p.EventHandle, GetCurrentProcess(), &event_, 0, FALSE,
                             DUPLICATE_SAME_ACCESS)) return HRESULT_FROM_WIN32(GetLastError());
        timer_ = CreateThreadpoolTimer([](PTP_CALLBACK_INSTANCE, void* arg, PTP_TIMER) {
            SetEvent(static_cast<HANDLE>(arg));
        }, event_, nullptr);
        return timer_ ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
    ~RenderStream() {
        if (state_) {
            std::lock_guard lock(state_->mutex);
            state_->alive = state_->started = state_->updating = false;
        }
        if (timer_) {
            SetThreadpoolTimer(timer_, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(timer_, TRUE);
            CloseThreadpoolTimer(timer_);
        }
        if (event_) CloseHandle(event_);
    }
    HRESULT STDMETHODCALLTYPE GetAvailableDynamicObjectCount(UINT32* count) override {
        if (!count) return E_POINTER;
        *count = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetService(REFIID, void** result) override {
        if (!result) return E_POINTER;
        *result = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Start() override {
        std::lock_guard lock(state_->mutex);
        if (!state_->started) {
            state_->started = true;
            FILETIME now{MAXDWORD, MAXDWORD};
            SetThreadpoolTimer(timer_, &now, kPeriodMs, 0);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stop() override {
        std::lock_guard lock(state_->mutex);
        SetThreadpoolTimer(timer_, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer_, TRUE);
        state_->started = state_->updating = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset() override {
        std::lock_guard lock(state_->mutex);
        if (state_->started) return SPTLAUDCLNT_E_STREAM_NOT_STOPPED;
        for (auto& slot : state_->channels) {
            if (auto channel = slot.lock()) channel->active = false;
            slot.reset();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE BeginUpdatingAudioObjects(UINT32* available, UINT32* frames) override {
        if (!available || !frames) return E_POINTER;
        *available = *frames = 0;
        std::lock_guard lock(state_->mutex);
        if (!state_->started || state_->updating) return SPTLAUDCLNT_E_OUT_OF_ORDER;
        state_->updating = true;
        *frames = kFrames;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EndUpdatingAudioObjects() override {
        std::array<float, 2 * kFrames> stereo{};
        {
            std::lock_guard lock(state_->mutex);
            if (!state_->updating) return SPTLAUDCLNT_E_OUT_OF_ORDER;
            for (UINT i = 1; i < kSpeakers; ++i) {
                auto channel = state_->channels[i].lock();
                if (!channel || !channel->active) continue;
                if (channel->written) {
                    const float pan = kPositions[i].x;
                    const float left = channel->volume * std::sqrt((1 - pan) * .5f);
                    const float right = channel->volume * std::sqrt((1 + pan) * .5f);
                    for (UINT f = 0; f < channel->frames; ++f) {
                        stereo[f * 2] += channel->samples[f] * left;
                        stereo[f * 2 + 1] += channel->samples[f] * right;
                    }
                    channel->written = false;
                }
                if (channel->ending) channel->active = false;
            }
            state_->updating = false;
        }
        for (float& v : stereo) v = std::clamp(v, -1.f, 1.f);
        return AudioSubmitEncodedBuffer(stereo.data(), sizeof(stereo), 2, 48000, AudioCodecFormat::PcmFloat32);
    }
    HRESULT STDMETHODCALLTYPE ActivateSpatialAudioObject(AudioObjectType type, ISpatialAudioObject** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        const auto bit = static_cast<unsigned>(type);
        if (type == AudioObjectType_Dynamic) return SPTLAUDCLNT_E_NO_MORE_OBJECTS;
        if (!std::has_single_bit(bit) || !(mask_ & bit)) return SPTLAUDCLNT_E_STATIC_OBJECT_NOT_AVAILABLE;
        std::lock_guard lock(state_->mutex);
        auto& slot = state_->channels[std::countr_zero(bit)];
        if (auto old = slot.lock(); old && old->active) return SPTLAUDCLNT_E_OBJECT_ALREADY_ACTIVE;
        try {
            auto channel = std::make_shared<Channel>();
            auto object = Make<SpatialObject>(state_, channel, type);
            if (!object) return E_OUTOFMEMORY;
            slot = channel;
            return object.CopyTo(out);
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
private:
    std::shared_ptr<StreamState> state_;
    unsigned mask_{};
    HANDLE event_{};
    PTP_TIMER timer_{};
};

class SpatialClient final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, ISpatialAudioClient> {
public:
    HRESULT STDMETHODCALLTYPE GetStaticObjectPosition(AudioObjectType type, float* x, float* y, float* z) override {
        if (!x || !y || !z) return E_POINTER;
        const auto bit = static_cast<unsigned>(type);
        if (!std::has_single_bit(bit) || !(bit & kStaticMask)) return E_INVALIDARG;
        const auto p = kPositions[std::countr_zero(bit)];
        *x = p.x; *y = p.y; *z = p.z;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNativeStaticObjectTypeMask(AudioObjectType* mask) override {
        if (!mask) return E_POINTER;
        *mask = static_cast<AudioObjectType>(kStaticMask);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetMaxDynamicObjectCount(UINT32* count) override {
        if (!count) return E_POINTER;
        *count = 0;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetSupportedAudioObjectFormatEnumerator(IAudioFormatEnumerator** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        auto formats = Make<Formats>();
        return formats ? formats.CopyTo(out) : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE GetMaxFrameCount(const WAVEFORMATEX* fmt, UINT32* frames) override {
        if (!frames) return E_POINTER;
        *frames = 0;
        if (!Supported(fmt)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        *frames = kFrames;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE IsAudioObjectFormatSupported(const WAVEFORMATEX* fmt) override {
        return Supported(fmt) ? S_OK : AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    HRESULT STDMETHODCALLTYPE IsSpatialAudioStreamAvailable(REFIID iid, const PROPVARIANT*) override {
        return iid == __uuidof(ISpatialAudioObjectRenderStream) ? S_OK : SPTLAUDCLNT_E_STREAM_NOT_AVAILABLE;
    }
    HRESULT STDMETHODCALLTYPE ActivateSpatialAudioStream(const PROPVARIANT* params, REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != __uuidof(ISpatialAudioObjectRenderStream)) return E_NOINTERFACE;
        if (!params || params->vt != VT_BLOB || !params->blob.pBlobData ||
            params->blob.cbSize != sizeof(SpatialAudioObjectRenderStreamActivationParams)) return E_INVALIDARG;
        SpatialAudioObjectRenderStreamActivationParams p;
        std::memcpy(&p, params->blob.pBlobData, sizeof(p));
        if (!Supported(p.ObjectFormat)) return AUDCLNT_E_UNSUPPORTED_FORMAT;
        if (!p.EventHandle || (static_cast<unsigned>(p.StaticObjectTypeMask) & ~kStaticMask)) return E_INVALIDARG;
        if (p.MinDynamicObjectCount) return SPTLAUDCLNT_E_NO_MORE_OBJECTS;
        try {
            auto stream = Make<RenderStream>();
            if (!stream) return E_OUTOFMEMORY;
            const HRESULT hr = stream->Initialize(p);
            if (FAILED(hr)) return hr;
            XSX_LOG_INFO("Audio", "Activated software spatial output at 48000 Hz with a 10 ms processing period");
            return stream->QueryInterface(iid, out);
        } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
    }
};
} // namespace

HRESULT CreateSoftwareSpatialClient(REFIID iid, void** out) noexcept {
    if (!out) return E_POINTER;
    *out = nullptr;
    if (iid != __uuidof(ISpatialAudioClient)) return E_NOINTERFACE;
    auto client = Make<SpatialClient>();
    return client ? client.CopyTo(iid, out) : E_OUTOFMEMORY;
}
} // namespace xsx::audio
