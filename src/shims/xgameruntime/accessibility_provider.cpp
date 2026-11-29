#include "shims/xgameruntime/accessibility_provider.h"
#include "common/logger.h"

#include <windows.h>
#include <objbase.h>
#include <sapi.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xsx::xgr {
namespace {

using Microsoft::WRL::ComPtr;

// GDK layouts (XAccessibility.h, XSpeechSynthesizer.h, XGameRuntimeTypes.h).
struct XColorAbi {
    std::uint8_t a, r, g, b;
};
struct ClosedCaptionPropertiesAbi {
    XColorAbi background, font, window;
    std::uint32_t font_edge_attribute; // XClosedCaptionFontEdgeAttribute::Default
    std::uint32_t font_style;          // XClosedCaptionFontStyle::Default
    float font_scale;
    bool enabled;
};
struct VoiceInformationAbi {
    const char* description;
    const char* display_name;
    std::uint32_t gender; // 0 female, 1 male
    const char* voice_id;
    const char* language;
};
using InstalledVoicesCallback = bool(CALLBACK*)(const VoiceInformationAbi* information, void* context);

std::atomic<bool> g_captions_enabled{false};
std::atomic<std::uint32_t> g_position_hint{0};
std::atomic<std::uint32_t> g_next_hypothesis{1};

std::string Utf8(const wchar_t* text) {
    if (!text || !*text) return {};
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 1) return {};
    std::string out(static_cast<std::size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), bytes, nullptr, nullptr);
    return out;
}

std::wstring Wide(const char* text) {
    if (!text || !*text) return {};
    const int chars = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (chars <= 1) return {};
    std::wstring out(static_cast<std::size_t>(chars - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), chars);
    return out;
}

// COM on the calling title thread for the duration of one call; an apartment the thread already has is kept.
// The synthesizer objects outlive the scope that created them and are used from other title threads. The
// process-wide multithreaded apartment is held for the life of the process (CoIncrementMTAUsage), so the
// CoUninitialize at the end of a scope never tears down the apartment of a live object. Before, the first scope
// ended COM on its thread and the next call on the voice failed with an access violation (AUD-27..34 test run).
class ComScope {
public:
    ComScope() noexcept : hr_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {
        static const bool mta_held = [] {
            CO_MTA_USAGE_COOKIE cookie{};
            const bool held = SUCCEEDED(CoIncrementMTAUsage(&cookie));
            // Without the held MTA a voice can outlive its apartment between two calls (AUD-30, A30-05).
            if (!held) XSX_LOG_ERROR("XAccessibility", "CoIncrementMTAUsage failed; speech objects may lose their apartment between calls");
            return held;
        }();
        (void)mta_held;
    }
    ~ComScope() {
        if (SUCCEEDED(hr_)) CoUninitialize();
    }
    bool Usable() const noexcept { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }
    HRESULT Result() const noexcept { return hr_; }

private:
    HRESULT hr_;
};

std::wstring TokenString(ISpObjectToken* token, const wchar_t* subkey, const wchar_t* value) {
    ComPtr<ISpDataKey> key;
    if (subkey) {
        if (FAILED(token->OpenKey(subkey, &key))) return {};
    } else {
        key = token;
    }
    LPWSTR text = nullptr;
    if (FAILED(key->GetStringValue(value, &text)) || !text) return {};
    std::wstring out(text);
    CoTaskMemFree(text);
    return out;
}

// SAPI stores the language as hexadecimal LCIDs ("409;9"); the GDK wants a BCP-47 name ("en-US").
std::string LanguageName(const std::wstring& lcids) {
    const auto first = lcids.substr(0, lcids.find(L';'));
    if (first.empty()) return {};
    const auto lcid = static_cast<LCID>(std::wcstoul(first.c_str(), nullptr, 16));
    wchar_t name[LOCALE_NAME_MAX_LENGTH]{};
    if (!LCIDToLocaleName(lcid, name, LOCALE_NAME_MAX_LENGTH, 0)) return {};
    return Utf8(name);
}

HRESULT EnumVoiceTokens(ComPtr<IEnumSpObjectTokens>& tokens) {
    ComPtr<ISpObjectTokenCategory> category;
    HRESULT hr = CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&category));
    if (SUCCEEDED(hr)) hr = category->SetId(SPCAT_VOICES, FALSE);
    if (SUCCEEDED(hr)) hr = category->EnumTokens(nullptr, nullptr, &tokens);
    return hr;
}

// AUD-30 (A30-04/05/06): handles own their objects through shared pointers. A call takes a reference under the
// handle lock and works outside it, so a concurrent close cannot free the object under it (before, the lock was
// released before the use). One voice speaks for one caller at a time: SetOutput and Speak of two threads on the
// same voice no longer redirect or purge each other's speech. A closed object is released outside the handle lock.
struct Synthesizer {
    ComPtr<ISpVoice> voice;
    std::mutex speak_mutex;
};
struct SynthesisStream {
    std::vector<std::uint8_t> wave; // a RIFF/WAVE file: 16-bit PCM, 22,050 Hz, mono
};

std::mutex g_handles_mutex;
std::unordered_map<const void*, std::shared_ptr<Synthesizer>> g_synthesizers;
std::unordered_map<const void*, std::shared_ptr<SynthesisStream>> g_streams;

template <class T>
std::shared_ptr<T> Acquire(const std::unordered_map<const void*, std::shared_ptr<T>>& map, const void* handle) {
    std::lock_guard lock(g_handles_mutex);
    const auto it = handle ? map.find(handle) : map.end();
    return it == map.end() ? nullptr : it->second;
}

// SAPI objects live in the multithreaded apartment, where every title thread may use them. A call from a thread in
// a single-threaded apartment (CoInitializeEx reported RPC_E_CHANGED_MODE) runs on a helper thread in the MTA
// instead of creating or using the objects in that STA without marshaling.
template <class F>
HRESULT InMta(const ComScope& com, F&& work) {
    if (com.Result() != RPC_E_CHANGED_MODE) return work();
    HRESULT hr = E_FAIL;
    std::thread helper([&] {
        ComScope mta;
        hr = mta.Usable() && mta.Result() != RPC_E_CHANGED_MODE ? work() : mta.Result();
    });
    helper.join();
    return hr;
}

// ---- closed captions and high contrast ----
HRESULT WINAPI VtClosedCaptionGetProperties(void*, ClosedCaptionPropertiesAbi* properties) {
    if (!properties) return E_POINTER;
    // The system's caption defaults: white text on an opaque black window, default edge and style.
    *properties = {};
    properties->background = {0xFF, 0x00, 0x00, 0x00};
    properties->font = {0xFF, 0xFF, 0xFF, 0xFF};
    properties->window = {0x00, 0x00, 0x00, 0x00};
    properties->font_scale = 1.0f;
    properties->enabled = g_captions_enabled.load(std::memory_order_relaxed);
    return S_OK;
}
HRESULT WINAPI VtClosedCaptionSetEnabled(void*, bool enabled) {
    g_captions_enabled.store(enabled, std::memory_order_relaxed);
    return S_OK;
}
HRESULT WINAPI VtHighContrastGetMode(void*, std::uint32_t* mode) {
    if (!mode) return E_POINTER;
    // The host's Windows setting: Off, or Dark/Light by the name of the active high-contrast scheme.
    HIGHCONTRASTW contrast{sizeof(contrast)};
    *mode = 0u;
    if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) && (contrast.dwFlags & HCF_HIGHCONTRASTON)) {
        const std::wstring scheme = contrast.lpszDefaultScheme ? contrast.lpszDefaultScheme : L"";
        *mode = scheme.find(L"Black") != std::wstring::npos ? 1u : scheme.find(L"White") != std::wstring::npos ? 2u : 3u;
    }
    return S_OK;
}

// ---- speech to text: the system overlay shows game chat transcriptions; here they go to the log ----
HRESULT WINAPI VtSttSetPositionHint(void*, std::uint32_t position) {
    if (position > 7u) return E_INVALIDARG;
    g_position_hint.store(position, std::memory_order_relaxed);
    return S_OK;
}
void LogTranscript(const char* what, const char* speaker, const char* content) {
    char line[512]{};
    std::snprintf(line, sizeof(line), "Speech to text %s: %s: %s", what, speaker ? speaker : "", content ? content : "");
    XSX_LOG_INFO("XAccessibility", line);
}
HRESULT WINAPI VtSttSendString(void*, const char* speaker, const char* content, std::uint32_t type) {
    if (!speaker || !content || type > 1u) return E_INVALIDARG;
    LogTranscript("string", speaker, content);
    return S_OK;
}
HRESULT WINAPI VtSttBeginHypothesis(void*, const char* speaker, const char* content, std::uint32_t type, std::uint32_t* id) {
    if (id) *id = 0u; // AUD-30 (A30-10): written on every path
    if (!speaker || !content || type > 1u || !id) return E_INVALIDARG;
    *id = g_next_hypothesis.fetch_add(1u, std::memory_order_relaxed);
    LogTranscript("hypothesis", speaker, content);
    return S_OK;
}
HRESULT WINAPI VtSttUpdateHypothesis(void*, std::uint32_t id, const char* content) {
    if (!id || !content) return E_INVALIDARG;
    return S_OK; // the final text is logged once
}
HRESULT WINAPI VtSttFinalizeHypothesis(void*, std::uint32_t id, const char* content) {
    if (!id || !content) return E_INVALIDARG;
    LogTranscript("final", "", content);
    return S_OK;
}
HRESULT WINAPI VtSttCancelHypothesis(void*, std::uint32_t id) {
    return id ? S_OK : E_INVALIDARG;
}

// ---- speech synthesizer (SAPI) ----
HRESULT WINAPI VtTtsEnumerateInstalledVoices(void*, void* context, InstalledVoicesCallback callback) {
    if (!callback) return E_INVALIDARG;
    ComScope com;
    if (!com.Usable()) return com.Result();
    return InMta(com, [&]() -> HRESULT {
    ComPtr<IEnumSpObjectTokens> tokens;
    const HRESULT hr = EnumVoiceTokens(tokens);
    if (FAILED(hr)) return hr;
    for (;;) {
        ComPtr<ISpObjectToken> token;
        ULONG fetched = 0;
        if (tokens->Next(1, &token, &fetched) != S_OK || !fetched) break;
        LPWSTR id = nullptr;
        if (FAILED(token->GetId(&id)) || !id) continue;
        const std::string voice_id = Utf8(id);
        CoTaskMemFree(id);
        const std::string display = Utf8(TokenString(token.Get(), nullptr, nullptr).c_str());
        const std::string name = Utf8(TokenString(token.Get(), L"Attributes", L"Name").c_str());
        const std::string language = LanguageName(TokenString(token.Get(), L"Attributes", L"Language"));
        const std::wstring gender = TokenString(token.Get(), L"Attributes", L"Gender");
        const VoiceInformationAbi info{display.c_str(), name.empty() ? display.c_str() : name.c_str(),
                                       gender == L"Male" ? 1u : 0u, voice_id.c_str(), language.c_str()};
        if (!callback(&info, context)) break;
    }
    return S_OK;
    });
}
HRESULT WINAPI VtTtsCreate(void*, void** handle) {
    if (!handle) return E_POINTER;
    *handle = nullptr;
    ComScope com;
    if (!com.Usable()) return com.Result();
    auto synthesizer = std::make_shared<Synthesizer>();
    const HRESULT hr = InMta(com, [&] {
        return CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&synthesizer->voice));
    });
    if (FAILED(hr)) {
        char line[96]{};
        std::snprintf(line, sizeof(line), "XSpeechSynthesizerCreate: no Windows speech engine (hr=0x%08lX)", static_cast<unsigned long>(hr));
        XSX_LOG_WARN("XAccessibility", line);
        return hr;
    }
    std::lock_guard lock(g_handles_mutex);
    g_synthesizers.emplace(synthesizer.get(), synthesizer);
    *handle = synthesizer.get();
    return S_OK;
}
HRESULT WINAPI VtTtsCloseHandle(void*, void* handle) {
    if (!handle) return S_OK;
    std::shared_ptr<Synthesizer> closed;
    {
        std::lock_guard lock(g_handles_mutex);
        const auto it = g_synthesizers.find(handle);
        if (it == g_synthesizers.end()) return E_INVALIDARG;
        closed = std::move(it->second);
        g_synthesizers.erase(it);
    }
    // The voice is released in COM, outside the handle lock; a call still using it holds its own reference.
    ComScope com;
    (void)InMta(com, [&] {
        closed.reset();
        return S_OK;
    });
    return S_OK;
}
HRESULT WINAPI VtTtsSetDefaultVoice(void*, void* handle) {
    const auto synthesizer = Acquire(g_synthesizers, handle);
    if (!synthesizer) return E_INVALIDARG;
    ComScope com;
    if (!com.Usable()) return com.Result();
    return InMta(com, [&] {
        std::lock_guard speak(synthesizer->speak_mutex);
        return synthesizer->voice->SetVoice(nullptr);
    });
}
HRESULT WINAPI VtTtsSetCustomVoice(void*, void* handle, const char* voice_id) {
    const auto synthesizer = Acquire(g_synthesizers, handle);
    if (!synthesizer || !voice_id) return E_INVALIDARG;
    ComScope com;
    if (!com.Usable()) return com.Result();
    return InMta(com, [&] {
        ComPtr<ISpObjectToken> token;
        HRESULT hr = CoCreateInstance(CLSID_SpObjectToken, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&token));
        if (SUCCEEDED(hr)) hr = token->SetId(nullptr, Wide(voice_id).c_str(), FALSE);
        std::lock_guard speak(synthesizer->speak_mutex);
        if (SUCCEEDED(hr)) hr = synthesizer->voice->SetVoice(token.Get());
        return hr;
    });
}

// Speaks into memory and returns a RIFF/WAVE file the title plays itself.
HRESULT Synthesize(void* handle, const char* text, bool ssml, void** stream_out) {
    if (!stream_out) return E_POINTER;
    *stream_out = nullptr;
    const auto synthesizer = Acquire(g_synthesizers, handle);
    if (!synthesizer || !text) return E_INVALIDARG;
    ComScope com;
    if (!com.Usable()) return com.Result();
    WAVEFORMATEX format{WAVE_FORMAT_PCM, 1, 22050, 22050 * 2, 2, 16, 0};
    ComPtr<IStream> memory;
    HGLOBAL global = nullptr;
    STATSTG stat{};
    const std::wstring wide = Wide(text);
    HRESULT hr = InMta(com, [&] {
        ComPtr<ISpStream> sp_stream;
        HRESULT r = CreateStreamOnHGlobal(nullptr, TRUE, &memory);
        if (SUCCEEDED(r)) r = CoCreateInstance(CLSID_SpStream, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sp_stream));
        if (SUCCEEDED(r)) r = sp_stream->SetBaseStream(memory.Get(), SPDFID_WaveFormatEx, &format);
        std::lock_guard speak(synthesizer->speak_mutex);
        if (SUCCEEDED(r)) r = synthesizer->voice->SetOutput(sp_stream.Get(), TRUE);
        if (SUCCEEDED(r)) {
            // Speech of this voice is serialized above; purging only drops this caller's own queued text.
            const DWORD flags = ssml ? (SPF_IS_XML | SPF_PARSE_SSML) : (SPF_IS_NOT_XML | SPF_PURGEBEFORESPEAK);
            r = synthesizer->voice->Speak(wide.c_str(), flags, nullptr);
            (void)synthesizer->voice->SetOutput(nullptr, TRUE);
        }
        if (SUCCEEDED(r)) r = GetHGlobalFromStream(memory.Get(), &global);
        if (SUCCEEDED(r)) r = memory->Stat(&stat, STATFLAG_NONAME);
        return r;
    });
    if (FAILED(hr)) return hr;
    const auto pcm_bytes = static_cast<std::uint32_t>(stat.cbSize.QuadPart);
    auto stream = std::make_shared<SynthesisStream>();
    stream->wave.resize(44u + pcm_bytes);
    auto* w = stream->wave.data();
    const auto put32 = [](std::uint8_t* at, std::uint32_t v) { std::memcpy(at, &v, 4); };
    const auto put16 = [](std::uint8_t* at, std::uint16_t v) { std::memcpy(at, &v, 2); };
    std::memcpy(w, "RIFF", 4);
    put32(w + 4, 36u + pcm_bytes);
    std::memcpy(w + 8, "WAVEfmt ", 8);
    put32(w + 16, 16u);
    put16(w + 20, format.wFormatTag);
    put16(w + 22, format.nChannels);
    put32(w + 24, format.nSamplesPerSec);
    put32(w + 28, format.nAvgBytesPerSec);
    put16(w + 32, format.nBlockAlign);
    put16(w + 34, format.wBitsPerSample);
    std::memcpy(w + 36, "data", 4);
    put32(w + 40, pcm_bytes);
    if (pcm_bytes) {
        const void* source = GlobalLock(global);
        if (!source) return E_FAIL;
        std::memcpy(w + 44, source, pcm_bytes);
        GlobalUnlock(global);
    }
    std::lock_guard lock(g_handles_mutex);
    g_streams.emplace(stream.get(), stream);
    *stream_out = stream.get();
    return S_OK;
}
HRESULT WINAPI VtTtsCreateStreamFromText(void*, void* handle, const char* text, void** stream) {
    return Synthesize(handle, text, false, stream);
}
HRESULT WINAPI VtTtsCreateStreamFromSsml(void*, void* handle, const char* ssml, void** stream) {
    return Synthesize(handle, ssml, true, stream);
}
HRESULT WINAPI VtTtsCloseStreamHandle(void*, void* stream) {
    std::shared_ptr<SynthesisStream> closed;
    {
        std::lock_guard lock(g_handles_mutex);
        const auto it = stream ? g_streams.find(stream) : g_streams.end();
        if (it == g_streams.end()) return E_INVALIDARG;
        closed = std::move(it->second);
        g_streams.erase(it);
    }
    return S_OK; // freed here, outside the handle lock, unless a reader still holds it
}
HRESULT WINAPI VtTtsGetStreamDataSize(void*, void* stream, std::size_t* size) {
    if (!size) return E_POINTER;
    *size = 0; // AUD-30 (A30-10): written on every path
    const auto data = Acquire(g_streams, stream);
    if (!data) return E_INVALIDARG;
    *size = data->wave.size();
    return S_OK;
}
HRESULT WINAPI VtTtsGetStreamData(void*, void* stream, std::size_t size, void* buffer, std::size_t* used) {
    if (used) *used = 0;
    const auto data = Acquire(g_streams, stream);
    if (!data || !buffer) return E_INVALIDARG;
    const auto& wave = data->wave;
    if (size < wave.size()) return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
    std::memcpy(buffer, wave.data(), wave.size());
    if (used) *used = wave.size();
    return S_OK;
}

} // namespace

const void* const* GetXAccessibilityVtable(const void* const* fallback) {
    static const void* vt[96]{};
    static std::once_flag built;
    std::call_once(built, [fallback] {
        std::memcpy(vt, fallback, sizeof(vt));
        vt[3] = reinterpret_cast<const void*>(&VtClosedCaptionGetProperties);   // +0x18
        vt[4] = reinterpret_cast<const void*>(&VtClosedCaptionSetEnabled);      // +0x20
        vt[5] = reinterpret_cast<const void*>(&VtHighContrastGetMode);          // +0x28
        vt[6] = reinterpret_cast<const void*>(&VtSttSetPositionHint);           // +0x30
        vt[7] = reinterpret_cast<const void*>(&VtSttSendString);                // +0x38
        vt[8] = reinterpret_cast<const void*>(&VtTtsEnumerateInstalledVoices);  // +0x40
        vt[9] = reinterpret_cast<const void*>(&VtTtsCreate);                    // +0x48
        vt[10] = reinterpret_cast<const void*>(&VtTtsCloseHandle);              // +0x50
        vt[11] = reinterpret_cast<const void*>(&VtTtsSetDefaultVoice);          // +0x58
        vt[12] = reinterpret_cast<const void*>(&VtTtsSetCustomVoice);           // +0x60
        vt[13] = reinterpret_cast<const void*>(&VtTtsCreateStreamFromText);     // +0x68
        vt[14] = reinterpret_cast<const void*>(&VtTtsCloseStreamHandle);        // +0x70
        vt[15] = reinterpret_cast<const void*>(&VtTtsGetStreamDataSize);        // +0x78
        vt[16] = reinterpret_cast<const void*>(&VtTtsGetStreamData);            // +0x80
        vt[17] = reinterpret_cast<const void*>(&VtSttBeginHypothesis);          // +0x88
        vt[18] = reinterpret_cast<const void*>(&VtSttUpdateHypothesis);         // +0x90
        vt[19] = reinterpret_cast<const void*>(&VtSttFinalizeHypothesis);       // +0x98
        vt[20] = reinterpret_cast<const void*>(&VtSttCancelHypothesis);         // +0xA0
        vt[21] = reinterpret_cast<const void*>(&VtTtsCreateStreamFromSsml);     // +0xA8
    });
    return vt;
}

} // namespace xsx::xgr
