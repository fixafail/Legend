#include "shims/xcrdapi/dstorage_types.h"
#include "shims/xcrdapi/decompression.h"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

extern "C" {
HRESULT WINAPI DStorageGetFactory(REFIID riid, void** ppv);
BOOL WINAPI XMemAllocatePhysicalPages(std::uint32_t flags,
                                      std::uintptr_t* num_pages_inout,
                                      std::uintptr_t* page_array_out);
BOOL WINAPI XMemFreePhysicalPages(std::uintptr_t num_pages, const std::uintptr_t* page_array);
void* WINAPI XMemMapPhysicalPages(void* virtual_address,
                                  std::uintptr_t num_pages,
                                  const std::uintptr_t* page_array);
BOOL WINAPI XMemVirtualAlloc(void* address,
                             std::size_t size,
                             std::uint32_t alloc_type,
                             std::uint32_t mem_attrs,
                             std::uint32_t protect);
}

namespace {

bool Check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "[FAIL] %s\n", msg);
        return false;
    }
    return true;
}

template <typename Fn>
Fn Slot(void* obj, std::size_t byte_offset) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<Fn>(vt[byte_offset / sizeof(void*)]);
}

// Erstellt einen gueltigen RFC-1950-Zlib-Stored-Strom fuer beliebige Rohdaten
std::vector<std::uint8_t> MakeZlibStored(const std::uint8_t* data, std::size_t len) {
    std::vector<std::uint8_t> out;
    out.push_back(0x78);
    out.push_back(0x01);
    std::size_t pos = 0;
    do {
        const std::size_t chunk = (len - pos > 65535u) ? 65535u : (len - pos);
        const bool is_final = (pos + chunk == len);
        out.push_back(is_final ? 0x01u : 0x00u);
        const std::uint16_t l16 = static_cast<std::uint16_t>(chunk);
        const std::uint16_t nl16 = static_cast<std::uint16_t>(~l16);
        out.push_back(static_cast<std::uint8_t>(l16 & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(l16 >> 8));
        out.push_back(static_cast<std::uint8_t>(nl16 & 0xFFu));
        out.push_back(static_cast<std::uint8_t>(nl16 >> 8));
        if (chunk > 0) {
            out.insert(out.end(), data + pos, data + pos + chunk);
        }
        pos += chunk;
    } while (pos < len);

    std::uint32_t s1 = 1;
    std::uint32_t s2 = 0;
    for (std::size_t i = 0; i < len; ++i) {
        s1 = (s1 + data[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    const std::uint32_t adler = (s2 << 16) | s1;
    out.push_back(static_cast<std::uint8_t>((adler >> 24) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((adler >> 16) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((adler >> 8) & 0xFFu));
    out.push_back(static_cast<std::uint8_t>(adler & 0xFFu));
    return out;
}

// COM-konformer ID3D12Fence-Mock (mit Signal auf Slot 10 / +0x50)
struct ComFenceMock {
    const void* const* vtable = nullptr;
    std::atomic<std::uint64_t> signaled_value{0};

    static HRESULT WINAPI Qi(ComFenceMock* self, REFIID riid, void** ppv) {
        static const GUID kIidFence = {0x0a753dcfu, 0xc4d8u, 0x4b91u, {0xadu, 0xf6u, 0xbeu, 0x5au, 0x60u, 0xd9u, 0x5au, 0x76u}};
        if (ppv && std::memcmp(&riid, &kIidFence, sizeof(GUID)) == 0) {
            *ppv = self;
            return S_OK;
        }
        if (ppv) *ppv = nullptr;
        return E_NOINTERFACE;
    }
    static ULONG WINAPI Ref(void*) { return 1; }
    static HRESULT WINAPI SignalSlot10(ComFenceMock* self, std::uint64_t val) {
        self->signaled_value.store(val, std::memory_order_release);
        return S_OK;
    }
};

const void* const kComFenceVt[11] = {
    reinterpret_cast<const void*>(&ComFenceMock::Qi),
    reinterpret_cast<const void*>(&ComFenceMock::Ref),
    reinterpret_cast<const void*>(&ComFenceMock::Ref),
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    reinterpret_cast<const void*>(&ComFenceMock::SignalSlot10), // Slot 10 (+0x50)
};

bool WaitStatus(void* status_obj, std::uint32_t idx) {
    auto fnIsComplete = Slot<bool(WINAPI*)(void*, std::uint32_t)>(status_obj, 0x18);
    for (int i = 0; i < 500; ++i) {
        if (fnIsComplete(status_obj, idx)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

} // namespace

int main() {
    // 1. Factory singleton & StagingBufferSize
    void* factory = nullptr;
    if (!Check(SUCCEEDED(DStorageGetFactory(xsx::ds::kIidIDStorageFactoryX1, &factory)) && factory != nullptr,
               "DStorageGetFactory failed")) {
        return 1;
    }
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(factory, 0x40)(factory, 0x2000000u)),
               "SetStagingBufferSize(32 MiB) failed")) {
        return 1;
    }
    // The factory answers IDStorageFactoryX, X1 and X2; slot 6 is SetCpuAffinity (HRESULT).
    for (const GUID& iid : {xsx::ds::kIidIDStorageFactoryX, xsx::ds::kIidIDStorageFactoryX1, xsx::ds::kIidIDStorageFactoryX2}) {
        void* alias = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, REFIID, void**)>(factory, 0x00)(factory, iid, &alias)) &&
                       alias == factory,
                   "Factory QueryInterface for IDStorageFactoryX/X1/X2 failed")) {
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(factory, 0x10)(factory);
    }
    if (!Check(Slot<HRESULT(WINAPI*)(void*, UINT64)>(factory, 0x30)(factory, 0x3ULL) == S_OK,
               "SetCpuAffinity (slot 6) did not return S_OK")) {
        return 1;
    }

    // 2. Temporaere Testdatei mit Raw + Dynamic-Huffman Zlib + Stored Zlib + BCPack BC1
    const auto tmp_path = std::filesystem::temp_directory_path() / L"xsx_xcrdapi_unit_test.bin";
    const std::string raw_text = "RPF9_HEADER_SCARLETT_RAW_BLOCK_0123456789ABCDEF";
    const std::string dyn_expected_unit = "Xbox Series X DirectStorage RFC1950 Dynamic Huffman Stream Test! ";
    std::string dyn_expected;
    for (int i = 0; i < 6; ++i) dyn_expected += dyn_expected_unit;
    static constexpr std::uint8_t kDynZlibStream[78] = {
        0x78, 0xDA, 0x8B, 0x48, 0xCA, 0xAF, 0x50, 0x08, 0x4E, 0x2D, 0xCA, 0x4C, 0x2D, 0x56, 0x88, 0x50,
        0x70, 0xC9, 0x2C, 0x4A, 0x4D, 0x2E, 0x09, 0x2E, 0xC9, 0x2F, 0x4A, 0x4C, 0x4F, 0x55, 0x08, 0x72,
        0x73, 0x36, 0xB4, 0x34, 0x35, 0x50, 0x70, 0xA9, 0xCC, 0x4B, 0xCC, 0xCD, 0x4C, 0x56, 0xF0, 0x28,
        0x4D, 0x4B, 0xCB, 0x4D, 0xCC, 0x53, 0x08, 0x2E, 0x29, 0x4A, 0x4D, 0xCC, 0x55, 0x08, 0x49, 0x2D,
        0x2E, 0x51, 0x54, 0x88, 0x18, 0x35, 0x80, 0x72, 0x03, 0x00, 0x72, 0xD6, 0x84, 0x7F
    };

    std::vector<std::uint8_t> cross_page_plain(256);
    for (std::size_t i = 0; i < cross_page_plain.size(); ++i) {
        cross_page_plain[i] = static_cast<std::uint8_t>((i * 37u + 11u) & 0xFFu);
    }
    const auto cross_page_zlib = MakeZlibStored(cross_page_plain.data(), cross_page_plain.size());

    // Upstream encoder symbols determine the expected output independently of native rANS decoding.
    const auto fixture = [](const char* name) {
        std::ifstream f(std::filesystem::path(XSX_TEST_FIXTURE_DIR) / name, std::ios::binary);
        return std::vector<std::uint8_t>{std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
    };
    const auto bcpk_payload = fixture("no_reference_bc1.bcpack");
    auto bc4_payload = fixture("two_endpoints_bc4.bcpack");
    if (!Check(!bcpk_payload.empty() && !bc4_payload.empty(), "Missing BCPack fixtures")) return 1;
    std::vector<std::uint8_t> bcpk_expected(64 * 8, 0xAA); // all 16 selectors are 2
    for (unsigned i = 0; i < 64; ++i) {
        const std::uint16_t red_green = static_cast<std::uint16_t>(((i % 15) << 11) | ((i % 28) << 5));
        const std::uint16_t blue = static_cast<std::uint16_t>((i + 3) % 15);
        std::memcpy(bcpk_expected.data() + i * 8, &red_green, sizeof(red_green));
        std::memcpy(bcpk_expected.data() + i * 8 + 2, &blue, sizeof(blue));
    }

    std::vector<std::uint8_t> overlap((std::max)(bcpk_payload.size(), bcpk_expected.size() + 3));
    std::copy(bcpk_payload.begin(), bcpk_payload.end(), overlap.begin());

    const std::uint64_t off_raw = 0;
    const std::uint64_t off_dyn = raw_text.size();
    const std::uint64_t off_cross = off_dyn + sizeof(kDynZlibStream);
    const std::uint64_t off_bcpk = off_cross + cross_page_zlib.size();
    {
        std::ofstream f(tmp_path, std::ios::binary | std::ios::trunc);
        f.write(raw_text.data(), static_cast<std::streamsize>(raw_text.size()));
        f.write(reinterpret_cast<const char*>(kDynZlibStream), sizeof(kDynZlibStream));
        f.write(reinterpret_cast<const char*>(cross_page_zlib.data()), static_cast<std::streamsize>(cross_page_zlib.size()));
        f.write(reinterpret_cast<const char*>(bcpk_payload.data()), static_cast<std::streamsize>(bcpk_payload.size()));
    }

    void* file_obj = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const wchar_t*, REFIID, void**)>(factory, 0x20)(
            factory, tmp_path.c_str(), xsx::ds::kIidIDStorageFileX, &file_obj)) && file_obj != nullptr,
            "OpenFile failed")) {
        return 1;
    }
    BY_HANDLE_FILE_INFORMATION finfo{};
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, BY_HANDLE_FILE_INFORMATION*)>(file_obj, 0x20)(file_obj, &finfo)) &&
               finfo.nFileSizeLow == off_bcpk + bcpk_payload.size(),
               "GetFileInformation size mismatch")) {
        return 1;
    }

    // 3. StatusArray + File Queue erstellen
    void* status_obj = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint32_t, const char*, REFIID, void**)>(factory, 0x28)(
            factory, 8, "TestStatus", xsx::ds::kIidIDStorageStatusArrayX, &status_obj)),
            "CreateStatusArray failed")) {
        return 1;
    }

    xsx::ds::DSTORAGE_QUEUE_DESC_X qdesc{};
    qdesc.source_type = 0;
    qdesc.capacity = 64;
    qdesc.priority = 2;
    qdesc.name = "fiDeviceDirectStorage";
    void* queue_obj = nullptr;
    if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, const xsx::ds::DSTORAGE_QUEUE_DESC_X*, REFIID, void**)>(factory, 0x18)(
            factory, &qdesc, xsx::ds::kIidIDStorageQueueX1, &queue_obj)),
            "CreateQueue failed")) {
        return 1;
    }

    auto fnEnqReq    = Slot<void(WINAPI*)(void*, const xsx::ds::DSTORAGE_REQUEST_X*)>(queue_obj, 0x18);
    auto fnEnqStat   = Slot<void(WINAPI*)(void*, void*, std::uint32_t)>(queue_obj, 0x20);
    auto fnEnqSignal = Slot<void(WINAPI*)(void*, void*, std::uint64_t)>(queue_obj, 0x28);
    auto fnSubmit    = Slot<void(WINAPI*)(void*)>(queue_obj, 0x30);
    auto fnCancel    = Slot<void(WINAPI*)(void*, std::uint64_t, std::uint64_t)>(queue_obj, 0x38);
    auto fnCloseQ    = Slot<void(WINAPI*)(void*)>(queue_obj, 0x40);
    auto fnGetErrEv  = Slot<HANDLE(WINAPI*)(void*)>(queue_obj, 0x48);
    auto fnRetrErr   = Slot<void(WINAPI*)(void*, xsx::ds::DSTORAGE_ERROR_RECORD_X*)>(queue_obj, 0x50);
    auto fnQueryQ    = Slot<void(WINAPI*)(void*, xsx::ds::DSTORAGE_QUEUE_INFO_X*)>(queue_obj, 0x58);
    auto fnEnqEvent  = Slot<void(WINAPI*)(void*, HANDLE)>(queue_obj, 0x60);

    // 4. Raw + Dynamic-Huffman Zlib + BCPack-Container + Cancel + Fence Signal + SetEvent testen
    std::vector<char> out_raw(raw_text.size() + 1, 0);
    std::vector<char> out_dyn(dyn_expected.size() + 1, 0);
    std::vector<std::uint8_t> out_bcpk(bcpk_expected.size(), 0);
    std::vector<std::uint8_t> canceled_buf(16, 0xCC);

    xsx::ds::DSTORAGE_REQUEST_X r_raw{};
    r_raw.destination = out_raw.data();
    r_raw.destination_size = static_cast<std::uint32_t>(raw_text.size());
    r_raw.source = file_obj;
    r_raw.file_offset = off_raw;
    r_raw.source_size = static_cast<std::uint32_t>(raw_text.size());

    xsx::ds::DSTORAGE_REQUEST_X r_dyn{};
    r_dyn.options = xsx::ds::kOptionZlibBit;
    r_dyn.destination = out_dyn.data();
    r_dyn.destination_size = static_cast<std::uint32_t>(dyn_expected.size());
    r_dyn.source = file_obj;
    r_dyn.file_offset = off_dyn;
    r_dyn.source_size = sizeof(kDynZlibStream);

    xsx::ds::DSTORAGE_REQUEST_X r_bcpk{};
    r_bcpk.options = 1u << 1; // DSTORAGE_BCPACK_MODE_BC1
    r_bcpk.destination = out_bcpk.data();
    r_bcpk.destination_size = static_cast<std::uint32_t>(out_bcpk.size());
    r_bcpk.source = file_obj;
    r_bcpk.file_offset = off_bcpk;
    r_bcpk.source_size = static_cast<std::uint32_t>(bcpk_payload.size());
    auto r_overlap = r_bcpk;
    r_overlap.options |= xsx::ds::kOptionSourceIsMemory;
    r_overlap.source = overlap.data();
    r_overlap.file_offset = 0;
    r_overlap.destination = overlap.data() + 3;

    xsx::ds::DSTORAGE_REQUEST_X r_cancel{};
    r_cancel.destination = canceled_buf.data();
    r_cancel.destination_size = static_cast<std::uint32_t>(canceled_buf.size());
    r_cancel.source = file_obj;
    r_cancel.file_offset = 0;
    r_cancel.source_size = 16;
    r_cancel.cancellation_tag = 0xCAFE0001ULL;

    // 5. Physischer xmem-Seiten-DMA ueber eine 64-KiB-Seitengrenze hinweg (Bit 21 = 0x200000)
    std::uintptr_t page_cnt = 2;
    std::uintptr_t pfns[2]{};
    if (!Check(XMemAllocatePhysicalPages(0, &page_cnt, pfns) == TRUE && page_cnt == 2,
               "XMemAllocatePhysicalPages failed for DirectStorage DMA test")) {
        return 1;
    }
    void* mapped_va = XMemMapPhysicalPages(nullptr, 2, pfns);
    if (!Check(mapped_va != nullptr, "XMemMapPhysicalPages failed")) {
        return 1;
    }

    constexpr std::uint16_t kCrossOffset = 65500u; // ueberlappt Page 0 -> Page 1 (65536)
    xsx::ds::DSTORAGE_REQUEST_X r_dma{};
    r_dma.options = xsx::ds::kOptionZlibBit | xsx::ds::kOptionDestIsPhysicalPages;
    r_dma.destination = pfns;
    r_dma.page_offset = kCrossOffset;
    r_dma.destination_size = static_cast<std::uint32_t>(cross_page_plain.size());
    r_dma.source = file_obj;
    r_dma.file_offset = off_cross;
    r_dma.source_size = static_cast<std::uint32_t>(cross_page_zlib.size());

    ComFenceMock fence{kComFenceVt};
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    fnEnqReq(queue_obj, &r_raw);
    fnEnqReq(queue_obj, &r_dyn);
    fnEnqReq(queue_obj, &r_bcpk);
    fnEnqReq(queue_obj, &r_cancel);
    fnEnqReq(queue_obj, &r_dma);
    fnCancel(queue_obj, 0xFFFFFFFFULL, 0xCAFE0001ULL);

    struct {
        xsx::ds::DSTORAGE_QUEUE_INFO_X info{};
        std::uint64_t canary = 0x457874656E646564ULL;
    } query;
    fnQueryQ(queue_obj, &query.info);
    if (!Check(query.info.empty_slot_count == 58 && query.info.request_count_until_auto_submit == 27 &&
               query.canary == 0x457874656E646564ULL, "Queue::Query must write the base layout and reserve one slot")) {
        return 1;
    }

    fnEnqReq(queue_obj, &r_overlap);
    std::uint64_t bc4_output = 0;
    xsx::ds::DSTORAGE_REQUEST_X bc4_request{};
    bc4_request.options = (4u << 1) | xsx::ds::kOptionSourceIsMemory;
    bc4_request.source = bc4_payload.data();
    bc4_request.source_size = static_cast<UINT>(bc4_payload.size());
    bc4_request.destination = &bc4_output;
    bc4_request.destination_size = sizeof(bc4_output);
    fnEnqReq(queue_obj, &bc4_request);

    fnEnqStat(queue_obj, status_obj, 0);
    fnEnqSignal(queue_obj, &fence, 42ULL);
    fnEnqEvent(queue_obj, ev);
    fnSubmit(queue_obj);

    if (!Check(WaitStatus(status_obj, 0), "StatusArray(0) timed out")) return 1;
    if (!Check(WaitForSingleObject(ev, 2000) == WAIT_OBJECT_0, "EnqueueSetEvent did not fire")) return 1;
    const HRESULT hr_batch = Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(status_obj, 0x20)(status_obj, 0);
    if (!Check(SUCCEEDED(hr_batch), "Batch HRESULT != S_OK")) return 1;
    // Endpoints 128 + 10 and 128 - 3, followed by sixteen 3-bit indices of 1.
    if (!Check(bc4_output == 0x2492492492497D8AULL, "BC4 endpoints or selectors differ")) return 1;
    if (!Check(std::string(out_raw.data()) == raw_text, "Raw file read mismatch")) return 1;
    if (!Check(std::string(out_dyn.data()) == dyn_expected, "RFC1950 Dynamic Huffman mismatch")) return 1;
    if (!Check(out_bcpk == bcpk_expected, "BCPack BC1 container decompression mismatch")) return 1;
    if (!Check(std::equal(bcpk_expected.begin(), bcpk_expected.end(), overlap.begin() + 3),
               "Overlapping memory-source BC1 request corrupted the bitstream")) return 1;
    if (!Check(canceled_buf[0] == 0xCC, "Canceled request unexpectedly overwrote buffer")) return 1;
    if (!Check(fence.signaled_value.load() == 42ULL, "EnqueueSignal did not invoke ID3D12Fence::Signal(42)")) return 1;

    const auto* dma_view = static_cast<const std::uint8_t*>(mapped_va) + kCrossOffset;
    if (!Check(std::memcmp(dma_view, cross_page_plain.data(), cross_page_plain.size()) == 0,
               "Multi-page xmem physical DMA payload mismatch")) {
        return 1;
    }
    std::printf("[PASS] Raw, Dynamic-Huffman Zlib, BCPack, Cancel, Fence & 64K-Crossing XMem DMA passed\n");

    // 6. Negativtest: Memory-Quelle + beschaedigter Adler-32 muss Fehler + ErrorEvent ausloesen
    auto corrupt = cross_page_zlib;
    corrupt.back() ^= 0xFFu;
    std::vector<std::uint8_t> bad_out(cross_page_plain.size(), 0);
    xsx::ds::DSTORAGE_REQUEST_X r_bad{};
    r_bad.options = xsx::ds::kOptionZlibBit | xsx::ds::kOptionSourceIsMemory;
    r_bad.destination = bad_out.data();
    r_bad.destination_size = static_cast<std::uint32_t>(bad_out.size());
    r_bad.source = corrupt.data();
    r_bad.source_size = static_cast<std::uint32_t>(corrupt.size());
    r_bad.name = "CorruptAdler32";

    fnEnqReq(queue_obj, &r_bad);
    fnEnqStat(queue_obj, status_obj, 1);
    fnSubmit(queue_obj);
    if (!Check(WaitStatus(status_obj, 1), "StatusArray(1) timed out")) return 1;
    const HRESULT hr_bad = Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(status_obj, 0x20)(status_obj, 1);
    HANDLE err_ev = fnGetErrEv(queue_obj);
    if (!Check(FAILED(hr_bad) && err_ev && WaitForSingleObject(err_ev, 500) == WAIT_OBJECT_0,
               "Corrupt Adler-32 did not fail or signal ErrorEvent")) {
        return 1;
    }
    xsx::ds::DSTORAGE_ERROR_RECORD_X erec{};
    fnRetrErr(queue_obj, &erec);
    if (!Check(erec.failure_count == 1 && FAILED(erec.first_failure.hresult), "RetrieveErrorRecord mismatch")) {
        return 1;
    }
    std::printf("[PASS] Memory-source Adler-32 negative test + ErrorEvent + RetrieveErrorRecord passed\n");

    // 7. Regressionstest (AUD-04): Abgeschnittener BCPack BC1-Header muss ERROR_INVALID_DATA melden + Queue::Release ohne Close()
    auto trunc_bcpk = bcpk_payload;
    trunc_bcpk.resize(trunc_bcpk.size() / 2);
    std::uint8_t trunc_out[64 * 8]{};
    xsx::ds::DSTORAGE_REQUEST_X r_trunc{};
    r_trunc.options = 2u | xsx::ds::kOptionSourceIsMemory;
    r_trunc.destination = trunc_out;
    r_trunc.destination_size = sizeof(trunc_out);
    r_trunc.source = trunc_bcpk.data();
    r_trunc.source_size = static_cast<std::uint32_t>(trunc_bcpk.size());
    fnEnqReq(queue_obj, &r_trunc);
    fnEnqStat(queue_obj, status_obj, 2);
    fnSubmit(queue_obj);
    if (!Check(WaitStatus(status_obj, 2), "StatusArray(2) timed out")) return 1;
    const HRESULT hr_trunc = Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(status_obj, 0x20)(status_obj, 2);
    if (!Check(hr_trunc == HRESULT_FROM_WIN32(ERROR_INVALID_DATA), "Truncated BCPack BC1 did not return ERROR_INVALID_DATA")) {
        return 1;
    }

    ResetEvent(ev);
    xsx::ds::DSTORAGE_REQUEST_X empty_request{};
    for (unsigned i = 0; i < 31; ++i) fnEnqReq(queue_obj, &empty_request);
    fnEnqEvent(queue_obj, ev);
    if (!Check(WaitForSingleObject(ev, 2000) == WAIT_OBJECT_0, "Half a queue must submit automatically")) return 1;
    CloseHandle(ev);
    // Queue 2 testen: Release() direkt ohne vorheriges Close() (AUD-04 DetachQueue-Check)
    xsx::ds::DSTORAGE_QUEUE_DESC1_X q2_desc{};
    q2_desc.base.capacity = 65000u; // testet Begrenzung auf 8192
    q2_desc.base.name = "ReleaseWithoutCloseQueue";
    void* queue2_obj = nullptr;
    auto fnCreateQ1 = Slot<HRESULT(WINAPI*)(void*, const xsx::ds::DSTORAGE_QUEUE_DESC1_X*, REFIID, void**)>(factory, 0x50);
    if (!Check(SUCCEEDED(fnCreateQ1(factory, &q2_desc, xsx::ds::kIidIDStorageQueueX1, &queue2_obj)) && queue2_obj != nullptr,
               "CreateQueue1 for queue2 failed")) {
        return 1;
    }
    xsx::ds::DSTORAGE_QUEUE_INFO_X q2_info{};
    fnQueryQ(queue2_obj, &q2_info);
    if (!Check(q2_info.desc.capacity == 8192u, "Queue capacity > 8192 was not clamped")) return 1;
    Slot<ULONG(WINAPI*)(void*)>(queue2_obj, 0x10)(queue2_obj); // Release ohne Close()

    // PKT-31 (RA C-07): a queue without auto-submit that the title fills past its capacity before its own Submit.
    // Before, EnqueueRequest waited for room only a Submit on the same, now blocked, thread could make.
    {
        xsx::ds::DSTORAGE_QUEUE_DESC1_X q3_desc{};
        q3_desc.base.capacity = 8u;
        q3_desc.base.name = "ManualSubmitQueue";
        q3_desc.options = 1u; // auto-submit disabled
        void* queue3_obj = nullptr;
        if (!Check(SUCCEEDED(fnCreateQ1(factory, &q3_desc, xsx::ds::kIidIDStorageQueueX1, &queue3_obj)) && queue3_obj,
                   "PKT-31 C-07: CreateQueue1 without auto-submit failed")) return 1;
        HANDLE done_ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        struct Fill {
            void* queue;
            HANDLE done;
        } fill{queue3_obj, done_ev};
        HANDLE filler = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            auto* f = static_cast<Fill*>(p);
            xsx::ds::DSTORAGE_REQUEST_X empty{};
            for (unsigned i = 0; i < 24; ++i) Slot<void(WINAPI*)(void*, const xsx::ds::DSTORAGE_REQUEST_X*)>(f->queue, 0x18)(f->queue, &empty);
            Slot<void(WINAPI*)(void*, HANDLE)>(f->queue, 0x60)(f->queue, f->done);
            Slot<void(WINAPI*)(void*)>(f->queue, 0x30)(f->queue);
            return 0u;
        }, &fill, 0, nullptr);
        const bool filled = filler && WaitForSingleObject(filler, 10000) == WAIT_OBJECT_0 &&
                            WaitForSingleObject(done_ev, 5000) == WAIT_OBJECT_0;
        if (filler) CloseHandle(filler);
        CloseHandle(done_ev);
        if (!Check(filled, "PKT-31 C-07: a full queue without auto-submit blocked the enqueuing thread")) return 1;
        Slot<void(WINAPI*)(void*)>(queue3_obj, 0x40)(queue3_obj);
        Slot<ULONG(WINAPI*)(void*)>(queue3_obj, 0x10)(queue3_obj);
    }
    // PKT-31 (RA C-07): a fence signal between a failed request and the status entry keeps the failure in the batch.
    {
        fnEnqReq(queue_obj, &r_bad);
        fnEnqSignal(queue_obj, &fence, 43ULL);
        fnEnqStat(queue_obj, status_obj, 3);
        fnSubmit(queue_obj);
        if (!Check(WaitStatus(status_obj, 3), "PKT-31 C-07: StatusArray(3) timed out")) return 1;
        const HRESULT hr_after_signal = Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(status_obj, 0x20)(status_obj, 3);
        if (!Check(FAILED(hr_after_signal) && fence.signaled_value.load() == 43ULL,
                   "PKT-31 C-07: a fence signal cleared the failure of the status batch")) return 1;
        // Negative control: the next batch without failures reports success.
        fnEnqReq(queue_obj, &r_raw);
        fnEnqStat(queue_obj, status_obj, 4);
        fnSubmit(queue_obj);
        if (!Check(WaitStatus(status_obj, 4) &&
                       SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(status_obj, 0x20)(status_obj, 4)),
                   "PKT-31 C-07: a clean batch after a failed one did not report success")) return 1;
    }
    std::printf("[PASS] PKT-31 DirectStorage: full manual-submit queue submits, Signal keeps the batch error\n");

    // 8. PKT-12 Lasttest: 4 parallele IDStorageQueueX1-Instanzen lesen gleichzeitig Raw- & Zlib-Chunks
    // aus derselben IDStorageFileX-Instanz (SRWLOCK Shared + FILE_FLAG_OVERLAPPED)
    {
        void* par_status = nullptr;
        if (!Check(SUCCEEDED(Slot<HRESULT(WINAPI*)(void*, std::uint32_t, const char*, REFIID, void**)>(factory, 0x28)(
                       factory, 4u, "ParallelRpfStatus", xsx::ds::kIidIDStorageStatusArrayX, &par_status)) &&
                       par_status != nullptr,
                   "CreateStatusArray(ParallelRpfStatus) failed")) {
            return 1;
        }
        void* par_queues[4]{};
        std::vector<char> par_raw[4];
        std::vector<char> par_dyn[4];
        for (std::uint32_t qi = 0; qi < 4u; ++qi) {
            xsx::ds::DSTORAGE_QUEUE_DESC1_X pqd{};
            pqd.base.capacity = 64u;
            pqd.base.priority = static_cast<std::int8_t>(qi & 3u);
            pqd.base.name = "ParallelRpfQueue";
            if (!Check(SUCCEEDED(fnCreateQ1(factory, &pqd, xsx::ds::kIidIDStorageQueueX1, &par_queues[qi])) &&
                           par_queues[qi] != nullptr,
                       "Parallel CreateQueue1 failed")) {
                return 1;
            }
            par_raw[qi].assign(raw_text.size() + 1u, 0);
            par_dyn[qi].assign(dyn_expected.size() + 1u, 0);
            for (int rep = 0; rep < 8; ++rep) {
                xsx::ds::DSTORAGE_REQUEST_X pr0{};
                pr0.destination = par_raw[qi].data();
                pr0.destination_size = static_cast<std::uint32_t>(raw_text.size());
                pr0.source = file_obj;
                pr0.file_offset = off_raw;
                pr0.source_size = static_cast<std::uint32_t>(raw_text.size());
                fnEnqReq(par_queues[qi], &pr0);

                xsx::ds::DSTORAGE_REQUEST_X pr1{};
                pr1.options = xsx::ds::kOptionZlibBit;
                pr1.destination = par_dyn[qi].data();
                pr1.destination_size = static_cast<std::uint32_t>(dyn_expected.size());
                pr1.source = file_obj;
                pr1.file_offset = off_dyn;
                pr1.source_size = sizeof(kDynZlibStream);
                fnEnqReq(par_queues[qi], &pr1);
            }
            fnEnqStat(par_queues[qi], par_status, qi);
        }
        ComFenceMock com_fence{kComFenceVt};
        for (std::uint32_t qi = 0; qi < 4u; ++qi) {
            if (qi == 3u) {
                fnEnqSignal(par_queues[qi], &com_fence, 777ULL);
            }
            fnSubmit(par_queues[qi]);
        }
        for (std::uint32_t qi = 0; qi < 4u; ++qi) {
            if (!Check(WaitStatus(par_status, qi), "Parallel RPF queue timed out")) return 1;
            const HRESULT phr = Slot<HRESULT(WINAPI*)(void*, std::uint32_t)>(par_status, 0x20)(par_status, qi);
            if (!Check(SUCCEEDED(phr) && std::string(par_raw[qi].data()) == raw_text &&
                           std::string(par_dyn[qi].data()) == dyn_expected,
                       "Parallel RPF queue payload mismatch")) {
                return 1;
            }
            fnCloseQ(par_queues[qi]);
            Slot<ULONG(WINAPI*)(void*)>(par_queues[qi], 0x10)(par_queues[qi]);
        }
        if (!Check(com_fence.signaled_value.load(std::memory_order_acquire) == 777ULL,
                   "COM ID3D12Fence::Signal (Slot 10 / +0x50) via EnqueueSignal failed")) {
            return 1;
        }
        Slot<ULONG(WINAPI*)(void*)>(par_status, 0x10)(par_status);
        std::printf("[PASS] PKT-12 4-queue concurrent SRWLOCK/OVERLAPPED RPF streaming + COM Fence Signal passed\n");
    }

    // RAGE DestroyQueue ruft nur Close() auf; pruefen wir Close() + sauberes Cleanup
    fnCloseQ(queue_obj);
    Slot<ULONG(WINAPI*)(void*)>(queue_obj, 0x10)(queue_obj);
    Slot<ULONG(WINAPI*)(void*)>(status_obj, 0x10)(status_obj);
    Slot<void(WINAPI*)(void*)>(file_obj, 0x18)(file_obj); // File::Close
    Slot<ULONG(WINAPI*)(void*)>(file_obj, 0x10)(file_obj);
    Slot<ULONG(WINAPI*)(void*)>(factory, 0x10)(factory);
    XMemFreePhysicalPages(2, pfns);

    std::error_code ec;
    std::filesystem::remove(tmp_path, ec);
    return 0;
}
