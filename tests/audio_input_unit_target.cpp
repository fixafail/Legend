#include "common/audio_engine.h"
#include "common/audio_endpoint.h"
#include "common/logger.h"
#include "common/telemetry.h"
#include "shims/gameinput/gameinput_types.h"

#include <windows.h>
#include <GameInput.h>
#include <spatialaudioclient.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

bool TestSpatialOutput() {
    using Microsoft::WRL::ComPtr;
    ComPtr<IMMDevice> device;
    ComPtr<ISpatialAudioClient> client;
    ComPtr<IAudioFormatEnumerator> formats;
    if (FAILED(xsx::audio::CreateSoftwareAudioEndpoint(&device)) ||
        FAILED(device->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                                reinterpret_cast<void**>(client.GetAddressOf()))) ||
        FAILED(client->GetSupportedAudioObjectFormatEnumerator(&formats))) return false;
    WAVEFORMATEX* format = nullptr;
    if (FAILED(formats->GetFormat(0, &format))) return false;
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    SpatialAudioObjectRenderStreamActivationParams params{};
    params.ObjectFormat = format;
    params.StaticObjectTypeMask = AudioObjectType_StereoLeft;
    params.EventHandle = event;
    params.Category = AudioCategory_GameEffects;
    PROPVARIANT args{};
    args.vt = VT_BLOB;
    args.blob = {sizeof(params), reinterpret_cast<BYTE*>(&params)};
    ComPtr<ISpatialAudioObjectRenderStream> stream;
    const HRESULT hr = client->ActivateSpatialAudioStream(&args, IID_PPV_ARGS(&stream));
    CoTaskMemFree(format);
    bool ok = SUCCEEDED(hr) && SUCCEEDED(stream->Start()) && WaitForSingleObject(event, 500) == WAIT_OBJECT_0;
    UINT32 frames = 0, available = 0, bytes = 0;
    BYTE* data = nullptr;
    ComPtr<ISpatialAudioObject> object;
    ok = ok && SUCCEEDED(stream->BeginUpdatingAudioObjects(&available, &frames)) && frames == 480 &&
         SUCCEEDED(stream->ActivateSpatialAudioObject(AudioObjectType_StereoLeft, &object)) &&
         SUCCEEDED(object->GetBuffer(&data, &bytes)) && bytes == frames * sizeof(float);
    if (ok) {
        std::fill_n(reinterpret_cast<float*>(data), frames, .25f);
        ok = SUCCEEDED(stream->EndUpdatingAudioObjects()) && WaitForSingleObject(event, 500) == WAIT_OBJECT_0 &&
             SUCCEEDED(stream->Stop()) && SUCCEEDED(stream->Reset());
        xsx::audio::XsxAudioTelemetry t{};
        xsx::audio::AudioGetTelemetry(&t);
        BOOL active = TRUE;
        ok = ok && SUCCEEDED(object->IsActive(&active)) && !active && t.audio_frames_submitted >= frames &&
             std::fabs(t.last_peak_amplitude - .25f) < .00001f;
    }
    if (event) CloseHandle(event);
    return ok;
}

template <typename Fn>
Fn VtblCall(void* obj, std::size_t byte_offset) noexcept {
    void** vtbl = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vtbl[byte_offset / sizeof(void*)]);
}

struct DeviceCbCapture {
    int calls = 0;
    IGameInputDevice* last_dev = nullptr;
    std::uint8_t device_id[32]{};
};

void CALLBACK OnTestDevice(GameInputCallbackToken /*token*/,
                           void* context,
                           IGameInputDevice* device,
                           uint64_t /*timestamp*/,
                           GameInputDeviceStatus currentStatus,
                           GameInputDeviceStatus /*previousStatus*/) {
    auto* cap = static_cast<DeviceCbCapture*>(context);
    if (!cap || !device) return;
    if ((currentStatus & GameInputDeviceConnected) == 0) return;
    ++cap->calls;
    if (!cap->last_dev) {
        cap->last_dev = device;
        cap->last_dev->AddRef();
        const GameInputDeviceInfo* info = device->GetDeviceInfo();
        if (info) {
            // GameInputDeviceInfo +0x20 = APP_LOCAL_DEVICE_ID (verifiziert @ 0x142211D7A)
            std::memcpy(cap->device_id, reinterpret_cast<const std::uint8_t*>(info) + 0x20u, 32u);
        }
    }
}

} // namespace

int main() {
    if (!TestSpatialOutput()) {
        std::fprintf(stderr, "[FAIL] Software spatial endpoint, render clock or mono object buffer\n");
        return 1;
    }
    xsx::SetLogConsoleEnabled(false);

    // ------------------------------------------------------------------------
    // 1. Audio-Subsystem: AcpHal.dll + xapu.dll + chad.dll + xsx_core AudioEngine
    // ------------------------------------------------------------------------
    HMODULE h_acp = LoadLibraryW(L"AcpHal.dll");
    HMODULE h_xapu = LoadLibraryW(L"xapu.dll");
    HMODULE h_chad = LoadLibraryW(L"chad.dll");
    if (!h_acp || !h_xapu || !h_chad) {
        std::fprintf(stderr, "[FAIL] Could not load audio shim DLLs\n");
        return 1;
    }

    auto pApuCreateHeap = reinterpret_cast<HRESULT(WINAPI*)(std::uint32_t, std::uint32_t)>(GetProcAddress(h_acp, "ApuCreateHeap"));
    auto pApuAlloc = reinterpret_cast<HRESULT(WINAPI*)(void**, void*, std::uint32_t, std::uint32_t, std::uint32_t)>(GetProcAddress(h_acp, "ApuAlloc"));
    auto pApuFree = reinterpret_cast<HRESULT(WINAPI*)(void*)>(GetProcAddress(h_acp, "ApuFree"));
    auto pApuValid = reinterpret_cast<BOOL(WINAPI*)(const void*, std::uint32_t)>(GetProcAddress(h_acp, "ApuIsVirtualAddressValid"));
    auto pApuTo32 = reinterpret_cast<std::uint32_t(WINAPI*)(const void*)>(GetProcAddress(h_acp, "ApuMapVirtualAddress"));
    auto pApuTo64 = reinterpret_cast<void*(WINAPI*)(std::uint32_t)>(GetProcAddress(h_acp, "ApuMapApuAddress"));
    auto pShapeAlloc = reinterpret_cast<HRESULT(WINAPI*)(void*)>(GetProcAddress(h_acp, "AcpHalAllocateShapeContexts"));
    auto pShapeRel = reinterpret_cast<HRESULT(WINAPI*)()>(GetProcAddress(h_acp, "AcpHalReleaseShapeContexts"));
    auto pHalCreate = reinterpret_cast<HRESULT(WINAPI*)(void**)>(GetProcAddress(h_acp, "AcpHalCreate"));

    if (FAILED(pApuCreateHeap(0x400000u, 0x226E00u))) {
        std::fprintf(stderr, "[FAIL] ApuCreateHeap failed\n");
        return 1;
    }

    void* apu_pcm = nullptr;
    if (FAILED(pApuAlloc(&apu_pcm, nullptr, 4096u, 2048u, 0u)) || !apu_pcm) {
        std::fprintf(stderr, "[FAIL] ApuAlloc failed\n");
        return 1;
    }
    if (!pApuValid(apu_pcm, 2048u) || pApuValid(static_cast<std::uint8_t*>(apu_pcm) + 1u, 2048u)) {
        std::fprintf(stderr, "[FAIL] ApuIsVirtualAddressValid alignment check failed\n");
        return 1;
    }
    const std::uint32_t apu32 = pApuTo32(apu_pcm);
    if (apu32 == 0u || pApuTo64(apu32) != apu_pcm) {
        std::fprintf(stderr, "[FAIL] ApuMapVirtualAddress / ApuMapApuAddress round-trip failed (0x%X)\n", apu32);
        return 1;
    }
    // PKT-31 (RA C-04): the title zero-extends a 32-bit APU address into a pointer; that holds only for an arena below
    // 4 GiB, which xsx_core.dll reserves when it loads.
    if (reinterpret_cast<std::uintptr_t>(apu_pcm) > 0xFFFFFFFFULL ||
        reinterpret_cast<std::uintptr_t>(apu_pcm) != static_cast<std::uintptr_t>(apu32)) {
        std::fprintf(stderr, "[FAIL] PKT-31 C-04: the APU arena lies above 4 GiB (%p, APU 0x%X)\n", apu_pcm, apu32);
        return 1;
    }

    // SHAPE Context Pool (+0x10 count = 0x15E -> +0x38 alloc ptr laut 0x1443AEC68)
    alignas(16) std::uint8_t shape_struct[0x80]{};
    *reinterpret_cast<std::uint32_t*>(shape_struct + 0x10u) = 0x15Eu;
    if (FAILED(pShapeAlloc(shape_struct))) {
        std::fprintf(stderr, "[FAIL] AcpHalAllocateShapeContexts failed\n");
        return 1;
    }
    void* shape_pool = *reinterpret_cast<void**>(shape_struct + 0x38u);
    if (!shape_pool) {
        std::fprintf(stderr, "[FAIL] SHAPE context pointer at +0x38 is null\n");
        return 1;
    }
    std::memset(shape_pool, 0xA5, 0x15Eu * 64u);

    // IAcpHal COM Vtable (+0x00 Connect, +0x10 SubmitCommand, +0x28 Release)
    void* acp_hal = nullptr;
    if (FAILED(pHalCreate(&acp_hal)) || !acp_hal) {
        std::fprintf(stderr, "[FAIL] AcpHalCreate failed\n");
        return 1;
    }
    if (FAILED(VtblCall<HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t)>(acp_hal, 0x00)(acp_hal, 0x1000u, 0x1000u))) {
        std::fprintf(stderr, "[FAIL] IAcpHal::Connect failed\n");
        return 1;
    }
    std::uint32_t acp_tok = 0xC0u;
    if (FAILED(VtblCall<HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, void*, std::uint32_t)>(acp_hal, 0x10)(
            acp_hal, 2u, 0xF0F0F0F0u, 0xFFFFFFFFu, &acp_tok, 0u))) {
        std::fprintf(stderr, "[FAIL] IAcpHal::SubmitCommand failed\n");
        return 1;
    }
    VtblCall<ULONG(WINAPI*)(void*)>(acp_hal, 0x28)(acp_hal);

    // XApu 3-Arg Connect, PCM16-Wave in ApuHeap, State-Machine Results (1->1, 5->3, 2->2)
    auto pXApuConnect = reinterpret_cast<HRESULT(WINAPI*)(void*, void*, void**)>(GetProcAddress(h_xapu, "XApuConnect"));
    auto pXApuDisconnect = reinterpret_cast<HRESULT(WINAPI*)(void*)>(GetProcAddress(h_xapu, "XApuDisconnect"));
    auto pXApuEnqueue = reinterpret_cast<HRESULT(WINAPI*)(void*, const void*, unsigned int)>(GetProcAddress(h_xapu, "XApuEnqueueCommand"));
    auto pXApuCount = reinterpret_cast<std::uint32_t(WINAPI*)(void*, unsigned int)>(GetProcAddress(h_xapu, "XApuGetResultCount"));
    auto pXApuDequeue = reinterpret_cast<HRESULT(WINAPI*)(void*, void*)>(GetProcAddress(h_xapu, "XApuDequeueResult"));

    auto* pcm_samples = static_cast<std::int16_t*>(apu_pcm);
    for (int i = 0; i < 512; ++i) {
        const float v = std::sin(static_cast<float>(i) * 0.1f) * 16000.0f;
        pcm_samples[i * 2 + 0] = static_cast<std::int16_t>(v);
        pcm_samples[i * 2 + 1] = static_cast<std::int16_t>(v);
    }

    void* xapu_h = nullptr;
    if (FAILED(pXApuConnect(nullptr, nullptr, &xapu_h)) || !xapu_h) {
        std::fprintf(stderr, "[FAIL] XApuConnect failed\n");
        return 1;
    }
    xsx::audio::XApuConnectConfig config{{1, 256, 2}, 1064960};
    void *workspace = nullptr, *session = nullptr, *second = nullptr, *other = nullptr;
    if (pXApuConnect(&config, &workspace, &session) != S_OK || !workspace || !session ||
        pApuTo64(pApuTo32(workspace)) != workspace) return 1;
    auto* bytes = static_cast<std::uint8_t*>(workspace);
    bytes[0] = 0xA3;
    bytes[config.shared_bytes - 1] = 0x5C;
    config.shared_bytes = 8113;
    if (pXApuConnect(&config, &second, &other) != S_OK || !second || second == workspace ||
        static_cast<std::uint8_t*>(second)[8112] != 0 || bytes[0] != 0xA3 || bytes[1064959] != 0x5C) return 1;
    pXApuDisconnect(other);
    pXApuDisconnect(session);
    config.shared_bytes = UINT32_MAX;
    if (pXApuConnect(&config, &workspace, &session) != E_OUTOFMEMORY || workspace || session ||
        pXApuConnect(&config, nullptr, &session) != E_INVALIDARG) return 1;
    xsx::audio::XApuPacket64 cmd1{}, cmd5{}, cmd2{};
    cmd1.words[0] = 1u; cmd1.words[1] = 7u;
    cmd5.words[0] = 5u; cmd5.words[1] = 7u; cmd5.words[13] = apu32; cmd5.words[14] = 2048u; cmd5.words[15] = 1u;
    cmd2.words[0] = 2u; cmd2.words[1] = 7u;
    pXApuEnqueue(xapu_h, &cmd1, 0u);
    pXApuEnqueue(xapu_h, &cmd5, 0u);
    pXApuEnqueue(xapu_h, &cmd2, 0u);

    if (pXApuCount(xapu_h, 0u) != 3u) {
        std::fprintf(stderr, "[FAIL] XApuGetResultCount expected 3, got %u\n", pXApuCount(xapu_h, 0u));
        return 1;
    }
    xsx::audio::XApuPacket64 r1{}, r2{}, r3{}, r4{};
    if (FAILED(pXApuDequeue(xapu_h, &r1)) || r1.words[0] != 1u || r1.words[1] != 7u ||
        FAILED(pXApuDequeue(xapu_h, &r2)) || r2.words[0] != 3u || r2.words[13] != apu32 ||
        FAILED(pXApuDequeue(xapu_h, &r3)) || r3.words[0] != 2u ||
        SUCCEEDED(pXApuDequeue(xapu_h, &r4))) {
        std::fprintf(stderr, "[FAIL] XApuDequeueResult state machine verification failed\n");
        return 1;
    }

    // Zusaetzlicher IMA-ADPCM + XMA2-Silence-Workaround-Pfad ueber chad + AudioEngine
    const std::uint8_t adpcm_pkt[36]{0x00, 0x10, 0x05, 0x00, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC};
    const std::uint8_t xma2_pkt[256]{0x80, 0x40, 0x20, 0x10};
    xsx::audio::AudioSubmitEncodedBuffer(adpcm_pkt, sizeof(adpcm_pkt), 1u, 48000u, xsx::audio::AudioCodecFormat::ImaAdpcm);
    xsx::audio::XsxAudioTelemetry adpcm_tel{};
    xsx::audio::AudioGetTelemetry(&adpcm_tel);
    xsx::audio::AudioSubmitEncodedBuffer(xma2_pkt, sizeof(xma2_pkt), 2u, 48000u, xsx::audio::AudioCodecFormat::Xma2Packet);

    auto pDspConn = reinterpret_cast<HRESULT(WINAPI*)(void*, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t, void**)>(
        GetProcAddress(h_chad, "XDspConnectWithMaximumStreamLimit"));
    auto pDspAct = reinterpret_cast<HRESULT(WINAPI*)(void*, const void*, xsx::audio::XDspStreamStatus**, void**)>(
        GetProcAddress(h_chad, "XDspActivate"));
    auto pDspSub = reinterpret_cast<HRESULT(WINAPI*)(void*, const void*, std::uint32_t*)>(
        GetProcAddress(h_chad, "XDspSubmitCommand"));
    auto pDspDeact = reinterpret_cast<HRESULT(WINAPI*)(void*)>(GetProcAddress(h_chad, "XDspDeactivate"));
    auto pDspDisc = reinterpret_cast<HRESULT(WINAPI*)(void*)>(GetProcAddress(h_chad, "XDspDisconnect"));

    void* chad_h = nullptr;
    if (FAILED(pDspConn(nullptr, 0u, 2u, 0x80u, 1u, &chad_h)) || !chad_h) {
        std::fprintf(stderr, "[FAIL] XDspConnectWithMaximumStreamLimit failed\n");
        return 1;
    }
    const std::uint32_t dsp_cfg[7]{1u, 1024u, 48000u, 2u, 0u, 0u, 0u};
    xsx::audio::XDspStreamStatus* status_a = nullptr;
    xsx::audio::XDspStreamStatus* status_b = nullptr;
    xsx::audio::XDspStreamStatus* status_overflow = reinterpret_cast<xsx::audio::XDspStreamStatus*>(0x1ULL);
    void* stream_a = nullptr;
    void* stream_b = nullptr;
    void* stream_overflow = reinterpret_cast<void*>(0x1ULL);
    if (FAILED(pDspAct(chad_h, dsp_cfg, &status_a, &stream_a)) || !status_a || !stream_a ||
        FAILED(pDspAct(chad_h, dsp_cfg, &status_b, &stream_b)) || !status_b || !stream_b ||
        status_a == status_b || stream_a == stream_b) {
        std::fprintf(stderr, "[FAIL] XDspActivate did not allocate distinct per-stream status buffers/handles\n");
        return 1;
    }
    // Stream limit (max_streams == 2) must reject a 3rd active stream and clear out-pointers without moving status_a/b.
    if (SUCCEEDED(pDspAct(chad_h, dsp_cfg, &status_overflow, &stream_overflow)) ||
        status_overflow != nullptr || stream_overflow != nullptr) {
        std::fprintf(stderr, "[FAIL] XDspActivate did not enforce max_streams limit\n");
        return 1;
    }
    const auto read_u32 = [](const void* base, std::size_t byte_off) -> std::uint32_t {
        std::uint32_t v = 0u;
        std::memcpy(&v, static_cast<const std::uint8_t*>(base) + byte_off, sizeof(v));
        return v;
    };
    // Initial status after XDspActivate (@ 0x1443B3D39..67): +0x04 completed == 0, +0x0C error == 0.
    if (read_u32(status_a, 0x04u) != 0u || read_u32(status_a, 0x0Cu) != 0u ||
        read_u32(status_b, 0x04u) != 0u || read_u32(status_b, 0x0Cu) != 0u) {
        std::fprintf(stderr, "[FAIL] Initial XDspStreamStatus fields not zeroed (+0x04=%u, +0x0C=%u)\n",
                     read_u32(status_a, 0x04u), read_u32(status_a, 0x0Cu));
        return 1;
    }

    alignas(64) float dsp_in[1024]{};
    alignas(64) float dsp_out[1024]{};
    for (std::size_t i = 0u; i < 1024u; ++i) {
        dsp_in[i] = std::sin(static_cast<float>(i + 1u) * 0.05f) * 0.75f + 0.125f;
        dsp_out[i] = -7.25f;
    }
    xsx::audio::XDspCommand dsp_cmd{{1.0f, 1.0f}, dsp_in, dsp_out, 0ULL};
    std::uint32_t bad_cmd_id = 99u;
    // Invalid stream handle must fail BEFORE touching output_buffer or status_a/status_b.
    if (SUCCEEDED(pDspSub(reinterpret_cast<void*>(0xDEADBEEFULL), &dsp_cmd, &bad_cmd_id)) ||
        bad_cmd_id != 0u || dsp_out[0] != -7.25f || dsp_out[1023] != -7.25f ||
        read_u32(status_a, 0x04u) != 0u) {
        std::fprintf(stderr, "[FAIL] Invalid stream handle modified output_buffer or succeeded\n");
        return 1;
    }

    std::uint32_t cmd_id_a1 = 0u, cmd_id_a2 = 0u, cmd_id_b1 = 0u;
    if (FAILED(pDspSub(stream_a, &dsp_cmd, &cmd_id_a1)) || cmd_id_a1 != 1u ||
        read_u32(status_a, 0x04u) != cmd_id_a1 || read_u32(status_a, 0x0Cu) != 0u ||
        read_u32(status_b, 0x04u) != 0u) {
        std::fprintf(stderr, "[FAIL] XDspSubmitCommand #1 status transition mismatch (cmd_id=%u, completed=%u, err=%u)\n",
                     cmd_id_a1, read_u32(status_a, 0x04u), read_u32(status_a, 0x0Cu));
        return 1;
    }
    if (std::memcmp(dsp_out, dsp_in, sizeof(dsp_in)) != 0) {
        std::fprintf(stderr, "[FAIL] XDspSubmitCommand unity-gain pass-through did not preserve 1024 float samples\n");
        return 1;
    }

    std::fill_n(dsp_out, 1024u, -1.0f);
    dsp_cmd.params[0] = 0.5f;
    dsp_cmd.params[1] = 0.25f;
    if (FAILED(pDspSub(stream_a, &dsp_cmd, &cmd_id_a2)) || cmd_id_a2 != 2u ||
        read_u32(status_a, 0x04u) != cmd_id_a2 || read_u32(status_a, 0x0Cu) != 0u ||
        FAILED(pDspSub(stream_b, &dsp_cmd, &cmd_id_b1)) || cmd_id_b1 != 1u ||
        read_u32(status_b, 0x04u) != cmd_id_b1 || read_u32(status_b, 0x0Cu) != 0u ||
        read_u32(status_a, 0x04u) != 2u) {
        std::fprintf(stderr, "[FAIL] Multi-submit / multi-stream XDspStreamStatus tracking failed\n");
        return 1;
    }
    for (std::size_t i = 0u; i < 1024u; ++i) {
        const float expected = dsp_in[i] * ((i < 512u) ? 0.5f : 0.25f);
        if (std::fabs(dsp_out[i] - expected) > 1e-6f) {
            std::fprintf(stderr, "[FAIL] XDspSubmitCommand gain scaling mismatch at sample %zu (got=%.6f expected=%.6f)\n",
                         i, dsp_out[i], expected);
            return 1;
        }
    }

    // Deactivating stream_a ends its lifetime: a subsequent submit on stream_a must fail WITHOUT modifying dsp_out,
    // while stream_b's status buffer stays valid.
    std::fill_n(dsp_out, 1024u, -3.5f);
    if (FAILED(pDspDeact(stream_a)) ||
        SUCCEEDED(pDspSub(stream_a, &dsp_cmd, &cmd_id_a1)) ||
        dsp_out[0] != -3.5f || dsp_out[512] != -3.5f || dsp_out[1023] != -3.5f ||
        read_u32(status_b, 0x04u) != 1u || read_u32(status_b, 0x0Cu) != 0u) {
        std::fprintf(stderr, "[FAIL] XDspDeactivate(stream_a) broke stream_b status, accepted retired stream, or touched output_buffer\n");
        return 1;
    }
    xsx::audio::XDspStreamStatus* status_c = nullptr;
    void* stream_c = nullptr;
    if (FAILED(pDspAct(chad_h, dsp_cfg, &status_c, &stream_c)) || !status_c || !stream_c ||
        read_u32(status_c, 0x04u) != 0u || read_u32(status_b, 0x04u) != 1u ||
        FAILED(pDspDeact(stream_b)) ||
        FAILED(pDspDeact(stream_c)) ||
        FAILED(pDspDisc(chad_h))) {
        std::fprintf(stderr, "[FAIL] chad.dll stream reuse / teardown failed\n");
        return 1;
    }

    pXApuDisconnect(xapu_h);
    pShapeRel();
    pApuFree(apu_pcm);

    xsx::audio::XsxAudioTelemetry audio_tel{};
    xsx::audio::AudioGetTelemetry(&audio_tel);
    if (audio_tel.audio_frames_submitted == 0ULL || adpcm_tel.last_peak_amplitude <= 0.0f ||
        audio_tel.last_peak_amplitude != 0.0f ||
        xsx::GlobalTelemetry().workaround_xma2_silence.load() == 0ULL ||
        (audio_tel.xaudio2_active == 0u && audio_tel.null_sink_active == 0u)) {
        std::fprintf(stderr, "[FAIL] AudioEngine telemetry invalid (frames=%llu, adpcm_peak=%.4f, xma_peak=%.4f, xa2=%u, null=%u)\n",
                     audio_tel.audio_frames_submitted, adpcm_tel.last_peak_amplitude, audio_tel.last_peak_amplitude,
                     audio_tel.xaudio2_active, audio_tel.null_sink_active);
        return 1;
    }

    // ------------------------------------------------------------------------
    // 2. GameInput.dll (@1 GameInputCreate COM Vtables, Callbacks, Readings & Rumble)
    // ------------------------------------------------------------------------
    // PKT-36: the auto-confirm window starts at the first input poll, so a reading taken before any injection
    // must carry A when the window starts at 0 s.
    SetEnvironmentVariableW(L"XSX_AUTO_CONFIRM_START", L"0-60");
    HMODULE h_gi = LoadLibraryW(L"GameInput.dll");
    if (!h_gi) {
        std::fprintf(stderr, "[FAIL] Could not load GameInput.dll\n");
        return 1;
    }
    auto pGiCreate = reinterpret_cast<HRESULT(WINAPI*)(void**)>(GetProcAddress(h_gi, MAKEINTRESOURCEA(1)));
    IGameInput* gi = nullptr;
    if (!pGiCreate || FAILED(pGiCreate(reinterpret_cast<void**>(&gi))) || !gi) {
        std::fprintf(stderr, "[FAIL] GameInputCreate (@1) failed\n");
        return 1;
    }

    DeviceCbCapture cb_cap{};
    GameInputCallbackToken dev_tok = 0u;
    if (FAILED(gi->RegisterDeviceCallback(nullptr, GameInputKindGamepad, GameInputDeviceConnected,
                                          GameInputBlockingEnumeration, &cb_cap, &OnTestDevice, &dev_tok)) ||
        cb_cap.calls == 0 || !cb_cap.last_dev || dev_tok == 0u) {
        std::fprintf(stderr, "[FAIL] RegisterDeviceCallback did not enumerate Gamepad synchronously\n");
        return 1;
    }
    bool id_nonzero = false;
    for (std::uint8_t b : cb_cap.device_id) {
        if (b != 0u) { id_nonzero = true; break; }
    }
    if (!id_nonzero) {
        std::fprintf(stderr, "[FAIL] GameInputDeviceInfo+0x20 APP_LOCAL_DEVICE_ID is all zeros\n");
        return 1;
    }

    {
        IGameInputReading* auto_read = nullptr;
        GameInputGamepadState auto_gp{};
        if (FAILED(gi->GetCurrentReading(GameInputKindGamepad, cb_cap.last_dev, &auto_read)) || !auto_read ||
            !auto_read->GetGamepadState(&auto_gp) || (auto_gp.buttons & GameInputGamepadA) == 0) {
            std::fprintf(stderr, "[FAIL] XSX_AUTO_CONFIRM_START=0-60: the first gamepad reading carries no A\n");
            if (auto_read) auto_read->Release();
            return 1;
        }
        auto_read->Release();
        std::printf("[PASS] GameInput auto-confirm: A in the first reading of the window\n");
    }

    xsx::input::IXsxGameInputTestControl* ctrl = nullptr;
    if (FAILED(gi->QueryInterface(xsx::input::kIidXsxGameInputTestControl, reinterpret_cast<void**>(&ctrl))) || !ctrl) {
        std::fprintf(stderr, "[FAIL] IXsxGameInputTestControl QI failed\n");
        return 1;
    }

    GameInputGamepadState inj_gp{};
    inj_gp.buttons = static_cast<GameInputGamepadButtons>(GameInputGamepadA | GameInputGamepadRightShoulder);
    inj_gp.leftTrigger = 0.75f;
    inj_gp.rightTrigger = 0.25f;
    inj_gp.leftThumbstickX = 0.5f;
    inj_gp.leftThumbstickY = -0.25f;
    ctrl->InjectGamepadState(&inj_gp);

    GameInputKeyState inj_keys[2]{};
    inj_keys[0] = {0x11u, 'W', 'W', false};
    inj_keys[1] = {0x39u, ' ', VK_SPACE, false};
    ctrl->InjectKeyState(2u, inj_keys);

    GameInputMouseState inj_mouse{GameInputMouseLeftButton, 640, 360, 0, 120};
    ctrl->InjectMouseState(&inj_mouse);

    IGameInputReading* gp_read = nullptr;
    if (FAILED(gi->GetCurrentReading(GameInputKindGamepad, cb_cap.last_dev, &gp_read)) || !gp_read) {
        std::fprintf(stderr, "[FAIL] GetCurrentReading(Gamepad) failed\n");
        return 1;
    }
    GameInputGamepadState out_gp{};
    if (!gp_read->GetGamepadState(&out_gp) || (out_gp.buttons & GameInputGamepadA) == 0 ||
        std::fabs(out_gp.leftTrigger - 0.75f) > 0.001f || std::fabs(out_gp.leftThumbstickX - 0.5f) > 0.001f) {
        std::fprintf(stderr, "[FAIL] GetGamepadState mismatch\n");
        return 1;
    }
    IGameInputReading* next_read = nullptr;
    IGameInputReading* unchanged = nullptr;
    if (FAILED(gi->GetCurrentReading(GameInputKindUiNavigation, cb_cap.last_dev, &unchanged)) ||
        unchanged != gp_read) {
        std::fprintf(stderr, "[FAIL] Gamepad and UI filters returned different readings for the same input\n");
        return 1;
    }
    unchanged->Release();
    const HRESULT hr_next = gi->GetNextReading(gp_read, GameInputKindGamepad, nullptr, &next_read);
    if (hr_next != GAMEINPUT_E_READING_NOT_FOUND || next_read != nullptr) {
        std::fprintf(stderr, "[FAIL] GetNextReading expected GAMEINPUT_E_READING_NOT_FOUND, got 0x%08X\n",
                     static_cast<unsigned>(hr_next));
        return 1;
    }

    inj_gp.buttons = GameInputGamepadY | GameInputGamepadDPadLeft;
    ctrl->InjectGamepadState(&inj_gp);
    GameInputUiNavigationState nav{};
    if (FAILED(gi->GetNextReading(gp_read, GameInputKindUiNavigation, cb_cap.last_dev, &next_read)) ||
        !next_read || !next_read->GetGamepadState(&out_gp) || out_gp.buttons != inj_gp.buttons ||
        !next_read->GetUiNavigationState(&nav) || !(nav.buttons & GameInputUiNavigationContext2) ||
        !(nav.buttons & GameInputUiNavigationLeft)) {
        std::fprintf(stderr, "[FAIL] NextReading missed a new input or its UI navigation action\n");
        return 1;
    }
    next_read->Release();
    next_read = nullptr;

    IGameInputReading* kb_read = nullptr;
    if (FAILED(gi->GetCurrentReading(GameInputKindKeyboard, nullptr, &kb_read)) || !kb_read || kb_read->GetKeyCount() != 2u) {
        std::fprintf(stderr, "[FAIL] GetCurrentReading(Keyboard) key count mismatch\n");
        return 1;
    }
    GameInputKeyState out_keys[2]{};
    if (kb_read->GetKeyState(2u, out_keys) != 2u || out_keys[0].virtualKey != 'W' || out_keys[1].virtualKey != VK_SPACE) {
        std::fprintf(stderr, "[FAIL] GetKeyState mismatch\n");
        return 1;
    }

    IGameInputReading* ms_read = nullptr;
    GameInputMouseState out_ms{};
    if (FAILED(gi->GetCurrentReading(GameInputKindMouse, nullptr, &ms_read)) || !ms_read ||
        !ms_read->GetMouseState(&out_ms) || out_ms.positionX != 640 || out_ms.wheelY != 120) {
        std::fprintf(stderr, "[FAIL] GetMouseState mismatch\n");
        return 1;
    }

    IGameInputReading* prev_read = nullptr;
    if (FAILED(gi->GetPreviousReading(ms_read, GameInputKindKeyboard, nullptr, &prev_read)) || !prev_read ||
        prev_read->GetKeyCount() != 2u) {
        std::fprintf(stderr, "[FAIL] GetPreviousReading chain check failed\n");
        return 1;
    }

    const GameInputRumbleParams rumble{0.4f, 0.9f, 0.1f, 0.2f};
    cb_cap.last_dev->SetRumbleState(&rumble);
    if (!gi->UnregisterCallback(dev_tok, 0u)) {
        std::fprintf(stderr, "[FAIL] UnregisterCallback returned false\n");
        return 1;
    }

    xsx::input::XsxGameInputTelemetry gi_tel{};
    ctrl->GetTelemetry(&gi_tel);
    if (gi_tel.rumble_calls != 1ULL || std::fabs(gi_tel.last_low_rumble - 0.4f) > 0.001f ||
        std::fabs(gi_tel.last_high_rumble - 0.9f) > 0.001f || gi_tel.readings_created < 4ULL) {
        std::fprintf(stderr, "[FAIL] GameInput telemetry mismatch\n");
        return 1;
    }

    prev_read->Release();
    ms_read->Release();
    kb_read->Release();
    gp_read->Release();
    cb_cap.last_dev->Release();
    ctrl->Release();
    gi->Release();
    FreeLibrary(h_gi);
    FreeLibrary(h_chad);
    FreeLibrary(h_xapu);
    FreeLibrary(h_acp);

    std::printf("[PASS] Audio-Subsystem: backend=%s, frames=%llu, xapu_cmds=%llu, xdsp_cmds=%llu, shapes=%u\n",
                audio_tel.xaudio2_active ? "XAudio2_9" : "NullSink",
                audio_tel.audio_frames_submitted,
                audio_tel.xapu_commands_enqueued,
                audio_tel.xdsp_commands_submitted,
                audio_tel.shape_context_count);
    std::printf("[PASS] GameInput COM: callbacks=%llu, readings=%llu, rumble=%llu (%.2f/%.2f), xinput=%u\n",
                gi_tel.device_callbacks_fired,
                gi_tel.readings_created,
                gi_tel.rumble_calls,
                gi_tel.last_low_rumble,
                gi_tel.last_high_rumble,
                gi_tel.xinput_loaded);
    std::fflush(stdout);
    return 0;
}
