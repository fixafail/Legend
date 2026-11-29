#include "common/audio_engine.h"
#include "common/api_abort.h"
#include <intrin.h>
#include "common/logger.h"
#include "common/telemetry.h"

#include <xaudio2.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace xsx::audio {

namespace {

constexpr std::size_t kApuArenaSize = 512ULL * 1024ULL * 1024ULL;
constexpr std::size_t kApuStartOffset = 0x1000ULL;
constexpr std::size_t kRingSlots = 8u;
constexpr std::size_t kRingMaxSamples = 4096u * 2u; // 4096 Stereo-Frames @ 48 kHz

struct ApuBlock {
    std::size_t offset = 0;
    std::size_t size = 0;
    bool in_use = false;
};

struct XApuInstance {
    std::mutex mutex;
    std::deque<XApuPacket64> results;
    void* shared_memory = nullptr;
    ~XApuInstance() { ApuHeapFree(shared_memory); }
};

struct XDspInstance;

struct XDspStream {
    alignas(16) XDspStreamStatus status{};
    XDspInstance* owner = nullptr;
    std::uint32_t next_cmd_id = 0u;
    std::uint8_t activate_config[32]{};
};

struct XDspInstance {
    std::uint32_t max_streams = 128u;
    bool active = false;
    XDspStream legacy_stream{};
    std::vector<std::unique_ptr<XDspStream>> streams;
};

struct AudioState {
    std::mutex dsp_mutex;
    std::unordered_set<XDspInstance*> dsp_engines;
    std::unordered_set<XDspStream*> dsp_streams;

    std::mutex apu_mutex;
    std::uint8_t* apu_base = nullptr;
    bool apu_above_4gib = false; // PKT-31 (C-04): no range below 4 GiB was free
    std::vector<ApuBlock> apu_blocks;
    void* shape_alloc_ptr = nullptr;
    std::uint32_t shape_count = 0;

    std::mutex engine_mutex;
    bool backend_initialized = false;
    bool xaudio2_active = false;
    bool null_sink_active = false;
    HMODULE xaudio2_dll = nullptr;
    IXAudio2* xa2 = nullptr;
    IXAudio2MasteringVoice* master_voice = nullptr;
    IXAudio2SourceVoice* source_voice = nullptr;
    std::array<std::vector<float>, kRingSlots> ring_buffers;
    std::size_t ring_cursor = 0;

    std::atomic<std::uint64_t> apu_alloc_count{0};
    std::atomic<std::uint64_t> apu_free_count{0};
    std::atomic<std::uint64_t> apu_bytes_allocated{0};
    std::atomic<std::uint64_t> acp_commands{0};
    std::atomic<std::uint64_t> xapu_commands_enqueued{0};
    std::atomic<std::uint64_t> xapu_results_dequeued{0};
    std::atomic<std::uint64_t> xdsp_commands_submitted{0};
    std::atomic<std::uint64_t> audio_frames_submitted{0};
    std::atomic<float> last_peak{0.0f};
};

AudioState& GetState() noexcept {
    static AudioState s;
    return s;
}

std::size_t AlignUp(std::size_t v, std::size_t align) noexcept {
    return (align <= 1u) ? v : ((v + align - 1u) & ~(align - 1u));
}

bool IsPowerOfTwo(std::uint32_t v) noexcept {
    return v != 0u && (v & (v - 1u)) == 0u;
}

void EnsureApuArenaLocked(AudioState& s) noexcept {
    if (s.apu_base) return;
    // Auf Xbox Series X liegt der APU-Heap im unteren < 4-GiB-Adressraum, sodass 32-Bit-APU_ADDRESS
    // und 64-Bit-CPU-Zeiger identisch sind (game_scarlett_master.exe zero-extended APU_ADDRESS direkt).
    // PKT-31 (C-04): any free range below 4 GiB, not only a few fixed hints, and reserved when xsx_core.dll loads
    // (g_apu_arena_at_load), before guest memory fills the low address space.
    MEM_ADDRESS_REQUIREMENTS req{};
    req.LowestStartingAddress = reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(0x10000000ULL));
    req.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<std::uintptr_t>(0xFFFFFFFFULL));
    MEM_EXTENDED_PARAMETER ext{};
    ext.Type = MemExtendedParameterAddressRequirements;
    ext.Pointer = &req;
    s.apu_base = static_cast<std::uint8_t*>(
        VirtualAlloc2(GetCurrentProcess(), nullptr, kApuArenaSize, MEM_RESERVE, PAGE_READWRITE, &ext, 1));
    if (!s.apu_base) {
        // A 32-bit APU address cannot name an arena above 4 GiB: ApuHeapMapTo32 then hands out offsets, which the
        // title's direct zero-extension would dereference wrongly. Reported, never silent.
        s.apu_above_4gib = true;
        s.apu_base = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kApuArenaSize, MEM_RESERVE, PAGE_READWRITE));
    }
    if (s.apu_base) {
        s.apu_blocks.clear();
        s.apu_blocks.push_back(ApuBlock{kApuStartOffset, kApuArenaSize - kApuStartOffset, false});
    }
}

// Logged once, from the first APU call (not from DllMain): where the arena is.
void ReportApuArenaOnce(const AudioState& s) noexcept {
    static std::atomic<bool> logged{false};
    if (logged.exchange(true)) return;
    char line[200]{};
    std::snprintf(line, sizeof(line), "APU arena %p +0x%zX%s", static_cast<const void*>(s.apu_base), kApuArenaSize,
                  s.apu_above_4gib ? " ABOVE 4 GiB: 32-bit APU addresses cannot name it, title pointers from them are wrong"
                                   : " below 4 GiB");
    if (s.apu_above_4gib) XSX_LOG_ERROR("Audio", line);
    else XSX_LOG_INFO("Audio", line);
}

[[maybe_unused]] const bool g_apu_arena_at_load = [] {
    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.apu_mutex);
    EnsureApuArenaLocked(s);
    return s.apu_base != nullptr;
}();

void EnsureBackendLocked(AudioState& s) noexcept {
    if (s.backend_initialized) return;
    s.backend_initialized = true;

    for (auto& slot : s.ring_buffers) {
        slot.resize(kRingMaxSamples, 0.0f);
    }

    // COM initialisieren und XAudio2_9 dynamisch ohne statische IAT-Abhaengigkeit laden
    HMODULE h_ole = LoadLibraryExW(L"ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (h_ole) {
        using CoInitFn = HRESULT(WINAPI*)(LPVOID, DWORD);
        auto pCoInit = reinterpret_cast<CoInitFn>(GetProcAddress(h_ole, "CoInitializeEx"));
        if (pCoInit) {
            (void)pCoInit(nullptr, COINIT_MULTITHREADED);
        }
    }

    s.xaudio2_dll = LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using PfnXAudio2Create = HRESULT(STDAPICALLTYPE*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
    auto pXAudio2Create = s.xaudio2_dll
                              ? reinterpret_cast<PfnXAudio2Create>(GetProcAddress(s.xaudio2_dll, "XAudio2Create"))
                              : nullptr;

    const char* phase = "XAudio2Create";
    HRESULT hr = pXAudio2Create ? pXAudio2Create(&s.xa2, 0u, XAUDIO2_DEFAULT_PROCESSOR)
                                : HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    if (SUCCEEDED(hr) && s.xa2) {
        phase = "CreateMasteringVoice";
        hr = s.xa2->CreateMasteringVoice(&s.master_voice, 2u, 48000u);
        if (SUCCEEDED(hr) && s.master_voice) {
            WAVEFORMATEX wfx{};
            wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
            wfx.nChannels = 2u;
            wfx.nSamplesPerSec = 48000u;
            wfx.wBitsPerSample = 32u;
            wfx.nBlockAlign = 8u;
            wfx.nAvgBytesPerSec = 48000u * 8u;
            phase = "CreateSourceVoice";
            hr = s.xa2->CreateSourceVoice(&s.source_voice, &wfx, 0u, 2.0f);
            if (SUCCEEDED(hr) && s.source_voice) {
                phase = "Start";
                hr = s.source_voice->Start(0u);
            }
            if (SUCCEEDED(hr) && s.source_voice) {
                s.xaudio2_active = true;
                s.null_sink_active = false;
                XSX_LOG_INFO("xsx_core", "AudioEngine initialized XAudio2_9 backend (48 kHz stereo float)");
                return;
            }
        }
    }

    if (s.source_voice) { s.source_voice->DestroyVoice(); s.source_voice = nullptr; }
    if (s.master_voice) { s.master_voice->DestroyVoice(); s.master_voice = nullptr; }
    if (s.xa2) { s.xa2->Release(); s.xa2 = nullptr; }
    s.xaudio2_active = false;
    s.null_sink_active = true;
    char message[150]{};
    std::snprintf(message, sizeof(message), "Audio output unavailable in %s (hr=0x%08lX), using null sink",
                  phase, static_cast<unsigned long>(hr));
    XSX_LOG_INFO("xsx_core", message);
}

// Dekodiert PCM16 / Float32 / IMA-ADPCM / XMA2-Header-Daten in Interleaved Stereo Float32
void DecodeToStereoFloat(const void* data,
                         std::uint32_t byte_size,
                         std::uint32_t channels,
                         AudioCodecFormat codec,
                         std::vector<float>& out_stereo) noexcept {
    out_stereo.clear();
    if (!data || byte_size == 0u) return;
    const std::uint32_t ch = (std::max<std::uint32_t>)(1u, (std::min<std::uint32_t>)(8u, channels));
    const auto* bytes = static_cast<const std::uint8_t*>(data);

    if (codec == AudioCodecFormat::PcmFloat32) {
        const std::size_t total_floats = byte_size / sizeof(float);
        const std::size_t frames = total_floats / ch;
        const auto* fptr = static_cast<const float*>(data);
        out_stereo.resize(frames * 2u, 0.0f);
        for (std::size_t i = 0; i < frames; ++i) {
            const float l = fptr[i * ch];
            const float r = (ch >= 2u) ? fptr[i * ch + 1u] : l;
            out_stereo[i * 2u + 0u] = (std::max)(-1.0f, (std::min)(1.0f, l));
            out_stereo[i * 2u + 1u] = (std::max)(-1.0f, (std::min)(1.0f, r));
        }
        return;
    }

    if (codec == AudioCodecFormat::PcmInt16) {
        const std::size_t total_i16 = byte_size / sizeof(std::int16_t);
        const std::size_t frames = total_i16 / ch;
        const auto* sptr = static_cast<const std::int16_t*>(data);
        out_stereo.resize(frames * 2u, 0.0f);
        for (std::size_t i = 0; i < frames; ++i) {
            const float l = static_cast<float>(sptr[i * ch]) / 32768.0f;
            const float r = (ch >= 2u) ? (static_cast<float>(sptr[i * ch + 1u]) / 32768.0f) : l;
            out_stereo[i * 2u + 0u] = l;
            out_stereo[i * 2u + 1u] = r;
        }
        return;
    }

    if (codec == AudioCodecFormat::ImaAdpcm && byte_size >= 4u) {
        static constexpr int kIndexTable[16] = {-1,-1,-1,-1,2,4,6,8,-1,-1,-1,-1,2,4,6,8};
        static constexpr int kStepTable[89] = {
            7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,
            118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,
            963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,
            5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,
            24623,27086,29794,32767
        };
        int pred = static_cast<std::int16_t>(bytes[0] | (bytes[1] << 8));
        int idx = (std::max)(0, (std::min)(88, static_cast<int>(bytes[2])));
        out_stereo.reserve((byte_size - 4u) * 4u);
        auto step_nibble = [&](int nib) {
            const int step = kStepTable[idx];
            int diff = step >> 3;
            if (nib & 1) diff += step >> 2;
            if (nib & 2) diff += step >> 1;
            if (nib & 4) diff += step;
            pred += (nib & 8) ? -diff : diff;
            pred = (std::max)(-32768, (std::min)(32767, pred));
            idx = (std::max)(0, (std::min)(88, idx + kIndexTable[nib & 15]));
            const float f = static_cast<float>(pred) / 32768.0f;
            out_stereo.push_back(f);
            out_stereo.push_back(f);
        };
        for (std::size_t i = 4u; i < byte_size; ++i) {
            step_nibble(bytes[i] & 0x0F);
            step_nibble((bytes[i] >> 4) & 0x0F);
        }
        return;
    }

    // Xma2Packet: XMA2-Bitstream-Decoder noch nicht implementiert -> saubere Stille (0.0f) + Workaround-Zaehler
    const std::size_t xma_frames = (std::max<std::size_t>)(128u, (std::min<std::size_t>)(1024u, byte_size / 2u));
    out_stereo.assign(xma_frames * 2u, 0.0f);
    const auto xma_hits = xsx::GlobalTelemetry().workaround_xma2_silence.fetch_add(1u, std::memory_order_relaxed);
    if (xma_hits == 0u) {
        XSX_LOG_WARN("audio_engine",
                     "XMA2 packet submitted without XMA2 bitstream decoder; outputting silence (counted in workaround_xma2_silence)");
    }
}

} // namespace

HRESULT ApuHeapCreate(std::uint32_t cached_size, std::uint32_t noncached_size) noexcept {
    (void)cached_size;
    (void)noncached_size;
    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.apu_mutex);
    EnsureApuArenaLocked(s);
    ReportApuArenaOnce(s);
    return s.apu_base ? S_OK : E_OUTOFMEMORY;
}

HRESULT ApuHeapAlloc(void** virtual_addr_out,
                     std::uint32_t size_bytes,
                     std::uint32_t alignment) noexcept {
    if (!virtual_addr_out) return E_INVALIDARG;
    *virtual_addr_out = nullptr;

    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.apu_mutex);
    EnsureApuArenaLocked(s);
    ReportApuArenaOnce(s);
    if (!s.apu_base) return E_OUTOFMEMORY;

    const std::size_t align = AlignUp((std::max<std::uint32_t>)(64u, alignment), 64u);
    const std::size_t req_sz = AlignUp((std::max<std::uint32_t>)(64u, size_bytes), 64u);

    for (std::size_t i = 0; i < s.apu_blocks.size(); ++i) {
        if (s.apu_blocks[i].in_use) continue;
        const std::size_t blk_off = s.apu_blocks[i].offset;
        const std::size_t blk_end = blk_off + s.apu_blocks[i].size;
        const std::size_t aligned_off = AlignUp(blk_off, align);
        if (aligned_off + req_sz > blk_end) continue;

        const std::size_t commit_sz = aligned_off - blk_off + req_sz;
        void* p = VirtualAlloc(s.apu_base + blk_off, commit_sz, MEM_COMMIT, PAGE_READWRITE);
        if (!p) return E_OUTOFMEMORY;

        const std::size_t prefix = aligned_off - blk_off;
        const std::size_t suffix = blk_end - (aligned_off + req_sz);
        std::vector<ApuBlock> replacement;
        if (prefix > 0u) replacement.push_back(ApuBlock{blk_off, prefix, false});
        replacement.push_back(ApuBlock{aligned_off, req_sz, true});
        if (suffix > 0u) replacement.push_back(ApuBlock{aligned_off + req_sz, suffix, false});
        s.apu_blocks.erase(s.apu_blocks.begin() + static_cast<std::ptrdiff_t>(i));
        s.apu_blocks.insert(s.apu_blocks.begin() + static_cast<std::ptrdiff_t>(i),
                            replacement.begin(), replacement.end());

        std::uint8_t* ptr = s.apu_base + aligned_off;
        std::memset(ptr, 0, req_sz);
        *virtual_addr_out = ptr;
        s.apu_alloc_count.fetch_add(1, std::memory_order_relaxed);
        s.apu_bytes_allocated.fetch_add(req_sz, std::memory_order_relaxed);
        return S_OK;
    }
    return E_OUTOFMEMORY;
}

HRESULT ApuHeapFree(void* virtual_addr) noexcept {
    if (!virtual_addr) return S_OK;
    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.apu_mutex);
    if (!s.apu_base) return S_OK;
    const auto base = reinterpret_cast<std::uintptr_t>(s.apu_base);
    const auto p = reinterpret_cast<std::uintptr_t>(virtual_addr);
    if (p < base || p >= base + kApuArenaSize) return S_OK;
    const std::size_t off = static_cast<std::size_t>(p - base);

    for (std::size_t i = 0; i < s.apu_blocks.size(); ++i) {
        if (s.apu_blocks[i].in_use && s.apu_blocks[i].offset == off) {
            s.apu_blocks[i].in_use = false;
            s.apu_free_count.fetch_add(1, std::memory_order_relaxed);
            if (i + 1u < s.apu_blocks.size() && !s.apu_blocks[i + 1u].in_use) {
                s.apu_blocks[i].size += s.apu_blocks[i + 1u].size;
                s.apu_blocks.erase(s.apu_blocks.begin() + static_cast<std::ptrdiff_t>(i + 1u));
            }
            if (i > 0u && !s.apu_blocks[i - 1u].in_use) {
                s.apu_blocks[i - 1u].size += s.apu_blocks[i].size;
                s.apu_blocks.erase(s.apu_blocks.begin() + static_cast<std::ptrdiff_t>(i));
            }
            break;
        }
    }
    return S_OK;
}

bool ApuHeapIsValid(const void* virtual_addr, std::uint32_t alignment) noexcept {
    if (!virtual_addr) return false;
    const auto addr = reinterpret_cast<std::uintptr_t>(virtual_addr);
    if (IsPowerOfTwo(alignment) && (addr & (static_cast<std::uintptr_t>(alignment) - 1u)) != 0u) {
        return false;
    }
    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.apu_mutex);
    if (!s.apu_base) return true;
    const auto base = reinterpret_cast<std::uintptr_t>(s.apu_base);
    return (addr >= base && addr < base + kApuArenaSize) || (addr > 0x10000ULL);
}

// AUD-31 (A31-N1): an APU address is the CPU address itself (the title zero-extends it). An address that does not fit
// in 32 bits, an arena above 4 GiB included, has no APU address; before, its offset or low half came back and the
// title's pointer from it was silently wrong. That stops the title with a report instead.
std::uint32_t ApuHeapMapTo32(const void* virtual_addr) noexcept {
    if (!virtual_addr) return 0u;
    const auto addr = reinterpret_cast<std::uintptr_t>(virtual_addr);
    if (addr > 0xFFFFFFFFULL) {
        char method[128]{};
        std::snprintf(method, sizeof(method), "ApuHeapMapTo32(%p): the address is above 4 GiB and has no 32-bit APU address",
                      virtual_addr);
        xsx::AbortUnimplementedApi("AcpHal", 0u, method, _ReturnAddress());
    }
    return static_cast<std::uint32_t>(addr);
}

void* ApuHeapMapTo64(std::uint32_t apu_addr) noexcept {
    if (apu_addr == 0u) return nullptr;
    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.apu_mutex);
    if (s.apu_base) {
        const auto base = reinterpret_cast<std::uintptr_t>(s.apu_base);
        if (base + kApuArenaSize <= 0xFFFFFFFFULL &&
            static_cast<std::uintptr_t>(apu_addr) >= base &&
            static_cast<std::uintptr_t>(apu_addr) < base + kApuArenaSize) {
            return reinterpret_cast<void*>(static_cast<std::uintptr_t>(apu_addr));
        }
        if (apu_addr < kApuArenaSize) {
            return s.apu_base + apu_addr;
        }
    }
    return reinterpret_cast<void*>(static_cast<std::uintptr_t>(apu_addr));
}

HRESULT AcpAllocateShapes(void* shape_struct) noexcept {
    std::uint32_t count = 0x15Eu; // Default 350 laut game_scarlett_master.exe @ 0x1443AEC68
    if (shape_struct) {
        const std::uint32_t req = *reinterpret_cast<const std::uint32_t*>(
            static_cast<const std::uint8_t*>(shape_struct) + 0x10u);
        if (req >= 1u && req <= 4096u) {
            count = req;
        }
    }

    void* buf = nullptr;
    const HRESULT hr = ApuHeapAlloc(&buf, count * 64u, 2048u);
    if (FAILED(hr) || !buf) return hr;

    auto& s = GetState();
    void* old = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.apu_mutex);
        old = s.shape_alloc_ptr;
        s.shape_alloc_ptr = buf;
        s.shape_count = count;
    }
    if (old) {
        (void)ApuHeapFree(old);
    }

    if (shape_struct) {
        // Schreibe allocated SHAPE context pool an Offset +0x38 (gelesen @ 0x1443AEC87)
        *reinterpret_cast<void**>(static_cast<std::uint8_t*>(shape_struct) + 0x38u) = buf;
    }
    return S_OK;
}

HRESULT AcpReleaseShapes() noexcept {
    auto& s = GetState();
    void* old = nullptr;
    {
        std::lock_guard<std::mutex> lock(s.apu_mutex);
        old = s.shape_alloc_ptr;
        s.shape_alloc_ptr = nullptr;
        s.shape_count = 0u;
    }
    if (old) (void)ApuHeapFree(old);
    return S_OK;
}

void AcpRecordCommand(std::uint32_t cmd_type) noexcept {
    (void)cmd_type;
    AudioEnsureStarted();
    GetState().acp_commands.fetch_add(1, std::memory_order_relaxed);
}

void AudioEnsureStarted() noexcept {
    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.engine_mutex);
    EnsureBackendLocked(s);
}

HRESULT AudioSubmitEncodedBuffer(const void* data,
                                 std::uint32_t byte_size,
                                 std::uint32_t channels,
                                 std::uint32_t sample_rate,
                                 AudioCodecFormat codec) noexcept {
    (void)sample_rate;
    if (!data || byte_size == 0u) return E_INVALIDARG;

    std::vector<float> stereo;
    DecodeToStereoFloat(data, byte_size, channels, codec, stereo);
    if (stereo.empty()) return S_OK;

    float peak = 0.0f;
    for (float v : stereo) {
        const float a = std::fabs(v);
        if (a > peak) peak = a;
    }

    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.engine_mutex);
    EnsureBackendLocked(s);

    const std::size_t frames = stereo.size() / 2u;
    s.audio_frames_submitted.fetch_add(frames, std::memory_order_relaxed);
    s.last_peak.store(peak, std::memory_order_relaxed);

    if (s.xaudio2_active && s.source_voice) {
        XAUDIO2_VOICE_STATE st{};
        s.source_voice->GetState(&st);
        if (st.BuffersQueued < kRingSlots - 1u) {
            auto& slot = s.ring_buffers[s.ring_cursor];
            s.ring_cursor = (s.ring_cursor + 1u) % kRingSlots;
            const std::size_t copy_samples = (std::min)(stereo.size(), kRingMaxSamples);
            std::memcpy(slot.data(), stereo.data(), copy_samples * sizeof(float));

            XAUDIO2_BUFFER buf{};
            buf.AudioBytes = static_cast<UINT32>(copy_samples * sizeof(float));
            buf.pAudioData = reinterpret_cast<const BYTE*>(slot.data());
            (void)s.source_voice->SubmitSourceBuffer(&buf);
        }
    }
    return S_OK;
}

HRESULT XApuEngineConnect(void** handle_out) noexcept {
    return XApuEngineConnect(nullptr, nullptr, handle_out);
}

HRESULT XApuEngineConnect(const XApuConnectConfig* config, void** shared_out, void** handle_out) noexcept {
    if (shared_out) *shared_out = nullptr;
    if (handle_out) *handle_out = nullptr;
    const auto size = config ? config->shared_bytes : 0u;
    if (!handle_out || (size && !shared_out) || (shared_out && shared_out == handle_out)) return E_INVALIDARG;

    std::unique_ptr<XApuInstance> inst;
    try {
        inst = std::make_unique<XApuInstance>();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    if (size) {
        const HRESULT hr = ApuHeapAlloc(&inst->shared_memory, size, 4096u);
        if (FAILED(hr)) return hr;
        *shared_out = inst->shared_memory;
    }
    AudioEnsureStarted();
    *handle_out = inst.release();
    return S_OK;
}

HRESULT XApuEngineDisconnect(void* handle) noexcept {
    if (handle && handle != reinterpret_cast<void*>(0x58415055ULL)) {
        delete static_cast<XApuInstance*>(handle);
    }
    return S_OK;
}

HRESULT XApuEngineEnqueue(void* handle, const XApuPacket64* cmd, std::uint32_t flags) noexcept {
    (void)flags;
    AudioEnsureStarted();
    GetState().xapu_commands_enqueued.fetch_add(1, std::memory_order_relaxed);

    auto* inst = static_cast<XApuInstance*>(handle);
    if (!cmd) return S_OK;

    // Optionaler direkt eingebetteter PCM16-Puffer (words[13] = APU-Addr, words[14] = Bytes bei >0 && <= 64 KiB)
    const std::uint32_t apu_buf = cmd->words[13];
    const std::uint32_t byte_len = cmd->words[14];
    if (apu_buf >= kApuStartOffset && apu_buf < kApuArenaSize && byte_len >= 4u && byte_len <= 65536u) {
        if (void* p = ApuHeapMapTo64(apu_buf)) {
            const std::uint32_t codec_tag = cmd->words[15];
            const auto fmt = (codec_tag <= 3u) ? static_cast<AudioCodecFormat>(codec_tag)
                                               : AudioCodecFormat::PcmInt16;
            (void)AudioSubmitEncodedBuffer(p, byte_len, 2u, 48000u, fmt);
        }
    }

    if (inst) {
        XApuPacket64 res{};
        const std::uint32_t cmd_type = cmd->words[0];
        // Exaktes XApuResult-Mapping laut game_scarlett_master.exe @ 0x144EAA8A8..0x144EAA92F:
        // cmd 1 (Create) -> res 1; cmd 5 (Play/Submit) -> res 3 (+0x34 Status); cmd 2 (Stop) -> res 2
        res.words[0] = (cmd_type == 5u) ? 3u : cmd_type;
        res.words[1] = cmd->words[1];
        res.words[13] = (cmd_type == 5u && cmd->words[13] == 0u) ? 1u : cmd->words[13];
        std::lock_guard<std::mutex> lock(inst->mutex);
        if (inst->results.size() < 4096u) {
            inst->results.push_back(res);
        }
    }
    return S_OK;
}

std::uint32_t XApuEngineGetResultCount(void* handle) noexcept {
    auto* inst = static_cast<XApuInstance*>(handle);
    if (!inst) return 0u;
    std::lock_guard<std::mutex> lock(inst->mutex);
    return static_cast<std::uint32_t>(inst->results.size());
}

HRESULT XApuEngineDequeue(void* handle, XApuPacket64* out_result) noexcept {
    auto* inst = static_cast<XApuInstance*>(handle);
    if (!inst || !out_result) return E_FAIL;
    std::lock_guard<std::mutex> lock(inst->mutex);
    if (inst->results.empty()) return E_FAIL;
    *out_result = inst->results.front();
    inst->results.pop_front();
    GetState().xapu_results_dequeued.fetch_add(1, std::memory_order_relaxed);
    return S_OK;
}

namespace {

constexpr std::size_t kXDspBlockBytes = 0x1000u;
constexpr std::size_t kXDspBlockFloats = kXDspBlockBytes / sizeof(float);

bool IsReadableDspBuffer(const void* ptr, std::size_t bytes) noexcept {
    if (!ptr || bytes == 0u) return false;
    const auto start = reinterpret_cast<std::uintptr_t>(ptr);
    if (bytes > UINTPTR_MAX - start) return false;
    const auto end = start + bytes;
    for (std::uintptr_t cur = start; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0u ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u ||
            (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                            PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0u) {
            return false;
        }
        const auto region_base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize > UINTPTR_MAX - region_base || region_base + mbi.RegionSize <= cur) {
            return false;
        }
        cur = region_base + mbi.RegionSize;
    }
    return true;
}

bool IsWritableDspBuffer(void* ptr, std::size_t bytes) noexcept {
    if (!ptr || bytes == 0u) return false;
    const auto start = reinterpret_cast<std::uintptr_t>(ptr);
    if (bytes > UINTPTR_MAX - start) return false;
    const auto end = start + bytes;
    for (std::uintptr_t cur = start; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0u ||
            mbi.State != MEM_COMMIT ||
            (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0u ||
            (mbi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) == 0u) {
            return false;
        }
        const auto region_base = reinterpret_cast<std::uintptr_t>(mbi.BaseAddress);
        if (mbi.RegionSize > UINTPTR_MAX - region_base || region_base + mbi.RegionSize <= cur) {
            return false;
        }
        cur = region_base + mbi.RegionSize;
    }
    return true;
}

bool ProcessDspCommandBlock(const XDspCommand& dsp_cmd) noexcept {
    if (dsp_cmd.reserved != 0ULL) return false;
    if (!dsp_cmd.input_buffer && !dsp_cmd.output_buffer) return true;
    if (!dsp_cmd.input_buffer || !dsp_cmd.output_buffer ||
        !IsReadableDspBuffer(dsp_cmd.input_buffer, kXDspBlockBytes) ||
        !IsWritableDspBuffer(dsp_cmd.output_buffer, kXDspBlockBytes)) {
        return false;
    }
    const auto* src = static_cast<const float*>(dsp_cmd.input_buffer);
    auto* dst = static_cast<float*>(dsp_cmd.output_buffer);
    const float g0 = std::isfinite(dsp_cmd.params[0]) ? dsp_cmd.params[0] : 1.0f;
    const float g1 = std::isfinite(dsp_cmd.params[1]) ? dsp_cmd.params[1] : g0;
    const std::size_t half = kXDspBlockFloats / 2u;
    for (std::size_t i = 0u; i < kXDspBlockFloats; ++i) {
        const float sample = src[i];
        const float gain = (i < half) ? g0 : g1;
        const float scaled = std::isfinite(sample) ? (sample * gain) : 0.0f;
        dst[i] = std::isfinite(scaled) ? scaled : 0.0f;
    }
    return true;
}

void PublishCompletedDspCommand(XDspStream& stream, std::uint32_t* out_cmd_id) noexcept {
    std::uint32_t id = ++stream.next_cmd_id;
    if (id == 0u) id = ++stream.next_cmd_id;
    stream.status.submitted_cmd_id = id;
    stream.status.active_flags = 0u;
    stream.status.error_code = 0;
    std::atomic_ref<std::uint32_t>(stream.status.completed_cmd_id).store(id, std::memory_order_release);
    if (out_cmd_id) *out_cmd_id = id;
}

} // namespace

HRESULT XDspEngineConnect(std::uint32_t max_streams, void** handle_out) noexcept {
    if (!handle_out) return E_INVALIDARG;
    *handle_out = nullptr;
    AudioEnsureStarted();
    std::unique_ptr<XDspInstance> inst;
    try {
        inst = std::make_unique<XDspInstance>();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    inst->max_streams = max_streams ? max_streams : 128u;
    inst->legacy_stream.owner = inst.get();
    auto* raw = inst.release();
    {
        auto& s = GetState();
        std::lock_guard<std::mutex> lock(s.dsp_mutex);
        s.dsp_engines.insert(raw);
    }
    *handle_out = raw;
    return S_OK;
}

HRESULT XDspEngineDisconnect(void* handle) noexcept {
    if (!handle) return E_INVALIDARG;
    if (handle == reinterpret_cast<void*>(0x43484144ULL)) return S_OK;
    std::unique_ptr<XDspInstance> owned;
    {
        auto& s = GetState();
        std::lock_guard<std::mutex> lock(s.dsp_mutex);
        auto* inst = static_cast<XDspInstance*>(handle);
        const auto it = s.dsp_engines.find(inst);
        if (it == s.dsp_engines.end()) return E_INVALIDARG;
        for (const auto& stream : inst->streams) {
            s.dsp_streams.erase(stream.get());
        }
        s.dsp_engines.erase(it);
        owned.reset(inst);
    }
    return S_OK;
}

HRESULT XDspEngineActivate(void* handle, bool active) noexcept {
    if (!active) {
        return XDspEngineDeactivateStream(handle);
    }
    return XDspEngineActivateStream(handle, nullptr, nullptr, nullptr);
}

HRESULT XDspEngineActivateStream(void* engine_handle,
                                 const void* config,
                                 XDspStreamStatus** status_out,
                                 void** stream_handle_out) noexcept {
    if (status_out) *status_out = nullptr;
    if (stream_handle_out) *stream_handle_out = nullptr;
    if (!engine_handle) return E_INVALIDARG;
    AudioEnsureStarted();

    auto& s = GetState();
    std::lock_guard<std::mutex> lock(s.dsp_mutex);
    auto* inst = static_cast<XDspInstance*>(engine_handle);
    if (s.dsp_engines.find(inst) == s.dsp_engines.end()) {
        return E_INVALIDARG;
    }
    if (!status_out && !stream_handle_out) {
        inst->active = true;
        return S_OK;
    }
    if (inst->streams.size() >= inst->max_streams) {
        return E_OUTOFMEMORY;
    }
    std::unique_ptr<XDspStream> stream;
    try {
        stream = std::make_unique<XDspStream>();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    }
    stream->owner = inst;
    if (config) {
        std::memcpy(stream->activate_config, config, 28u);
    }
    auto* raw = stream.get();
    inst->streams.push_back(std::move(stream));
    s.dsp_streams.insert(raw);
    inst->active = true;
    if (status_out) *status_out = &raw->status;
    if (stream_handle_out) *stream_handle_out = raw;
    return S_OK;
}

HRESULT XDspEngineDeactivateStream(void* stream_or_engine_handle) noexcept {
    if (!stream_or_engine_handle) return E_INVALIDARG;
    std::unique_ptr<XDspStream> retired;
    {
        auto& s = GetState();
        std::lock_guard<std::mutex> lock(s.dsp_mutex);
        auto* stream = static_cast<XDspStream*>(stream_or_engine_handle);
        const auto sit = s.dsp_streams.find(stream);
        if (sit != s.dsp_streams.end()) {
            s.dsp_streams.erase(sit);
            if (XDspInstance* owner = stream->owner) {
                auto& vec = owner->streams;
                for (auto it = vec.begin(); it != vec.end(); ++it) {
                    if (it->get() == stream) {
                        retired = std::move(*it);
                        vec.erase(it);
                        break;
                    }
                }
                if (vec.empty()) owner->active = false;
            }
            return S_OK;
        }
        auto* inst = static_cast<XDspInstance*>(stream_or_engine_handle);
        if (s.dsp_engines.find(inst) != s.dsp_engines.end()) {
            inst->active = false;
            return S_OK;
        }
    }
    return E_INVALIDARG;
}

HRESULT XDspEngineSubmit(void* stream_or_engine_handle,
                         const void* cmd,
                         std::uint32_t* out_cmd_id) noexcept {
    if (out_cmd_id) *out_cmd_id = 0u;
    if (!stream_or_engine_handle || !cmd) return E_INVALIDARG;
    AudioEnsureStarted();

    const auto* dsp_cmd = static_cast<const XDspCommand*>(cmd);
    {
        auto& s = GetState();
        std::lock_guard<std::mutex> lock(s.dsp_mutex);
        XDspStream* target_stream = nullptr;
        auto* stream = static_cast<XDspStream*>(stream_or_engine_handle);
        if (s.dsp_streams.find(stream) != s.dsp_streams.end()) {
            target_stream = stream;
        } else {
            auto* inst = static_cast<XDspInstance*>(stream_or_engine_handle);
            if (s.dsp_engines.find(inst) == s.dsp_engines.end() || !inst->active) {
                return E_INVALIDARG;
            }
            target_stream = &inst->legacy_stream;
        }
        if (!ProcessDspCommandBlock(*dsp_cmd)) {
            return E_INVALIDARG;
        }
        PublishCompletedDspCommand(*target_stream, out_cmd_id);
        s.xdsp_commands_submitted.fetch_add(1, std::memory_order_relaxed);
    }
    return S_OK;
}

void AudioGetTelemetry(XsxAudioTelemetry* out) noexcept {
    if (!out) return;
    auto& s = GetState();
    out->apu_alloc_count = s.apu_alloc_count.load(std::memory_order_relaxed);
    out->apu_free_count = s.apu_free_count.load(std::memory_order_relaxed);
    out->apu_bytes_allocated = s.apu_bytes_allocated.load(std::memory_order_relaxed);
    out->acp_commands = s.acp_commands.load(std::memory_order_relaxed);
    out->xapu_commands_enqueued = s.xapu_commands_enqueued.load(std::memory_order_relaxed);
    out->xapu_results_dequeued = s.xapu_results_dequeued.load(std::memory_order_relaxed);
    out->xdsp_commands_submitted = s.xdsp_commands_submitted.load(std::memory_order_relaxed);
    out->audio_frames_submitted = s.audio_frames_submitted.load(std::memory_order_relaxed);
    out->last_peak_amplitude = s.last_peak.load(std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(s.engine_mutex);
    out->xaudio2_active = s.xaudio2_active ? 1u : 0u;
    out->null_sink_active = s.null_sink_active ? 1u : 0u;
    std::lock_guard<std::mutex> apu_lock(s.apu_mutex);
    out->shape_context_count = s.shape_count;
}

} // namespace xsx::audio
