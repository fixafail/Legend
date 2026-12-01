#include "shims/d3d12_xs/d3d12_pso_library.h"
#include "shims/d3d12_xs/d3d12_pipeline_stream.h"
#include "shader/dxbc_container.h"
#include <charconv>
#include <fstream>
#include "common/logger.h"
#include "common/telemetry.h"

#include <algorithm>
#include <dxgi1_4.h>
#include <cstdio>
#include <cstring>
#include <limits>

namespace xsx::d3d {

namespace {

inline constexpr char kPlibMagic[8] = {'X', 'S', 'X', 'P', 'L', 'I', 'B', '1'};
// Version 3 (AUD-22, A22-02): the header and the file name carry the adapter's PCI identity (vendor and device in the
// high word, subsystem in the low word) instead of its LUID, which Windows keeps only until the next restart.
inline constexpr std::uint32_t kPlibVersion = 3u;

#pragma pack(push, 1)
struct PlibDiskHeader {
    char magic[8];
    std::uint32_t version;
    std::int32_t luid_high; // adapter identity: (vendor << 16) | device
    std::uint32_t luid_low; // adapter identity: subsystem
    std::uint32_t index_bytes;
    std::uint64_t compiler_fingerprint;
    std::uint64_t payload_size;
    std::uint64_t payload_fnv1a64;
};
#pragma pack(pop)
static_assert(sizeof(PlibDiskHeader) == 48, "PlibDiskHeader must be 48 bytes");

// AUD-22 (A22-02): the adapter's PCI identity, which stays the same across restarts. The driver itself refuses a library
// of another adapter or driver (CreatePipelineLibrary), so this only keeps libraries of different GPUs apart.
LUID StableAdapterIdentity(ID3D12Device* dev) noexcept {
    const LUID luid = dev->GetAdapterLuid();
    LUID id{};
    HMODULE h_dxgi = LoadLibraryExW(L"dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    using PfnCreateDXGIFactory1 = HRESULT(WINAPI*)(REFIID, void**);
    const auto create = h_dxgi ? reinterpret_cast<PfnCreateDXGIFactory1>(GetProcAddress(h_dxgi, "CreateDXGIFactory1")) : nullptr;
    IDXGIFactory4* factory = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    DXGI_ADAPTER_DESC1 desc{};
    if (create && SUCCEEDED(create(__uuidof(IDXGIFactory4), reinterpret_cast<void**>(&factory))) && factory &&
        SUCCEEDED(factory->EnumAdapterByLuid(luid, __uuidof(IDXGIAdapter1), reinterpret_cast<void**>(&adapter))) && adapter &&
        SUCCEEDED(adapter->GetDesc1(&desc))) {
        id.HighPart = static_cast<LONG>((desc.VendorId << 16) | (desc.DeviceId & 0xFFFFu));
        id.LowPart = desc.SubSysId;
    } else {
        // No DXGI view of the adapter: its LUID is still a valid namespace for this boot.
        id = luid;
        XSX_LOG_WARN("D3D12", "Native pipeline cache: the adapter's PCI identity is unavailable; the cache is keyed by its LUID");
    }
    if (adapter) adapter->Release();
    if (factory) factory->Release();
    return id;
}

// AUD-22 (A22-02): files no build can load any more: segments written with an older header version (the LUID-keyed
// files of version 2 and earlier, whose name no later restart matches) and the .tmp files a crash left behind. Files of
// other adapters in the current version stay. Each removal is logged.
void RemoveObsoletePipelineFilesUnguarded(const std::filesystem::path& dir, const std::wstring& own_stem) {
    std::error_code ec;
    std::vector<std::filesystem::path> obsolete;
    for (std::filesystem::directory_iterator it(dir, ec), end; it != end && !ec; it.increment(ec)) {
        const auto& path = it->path();
        const auto name = path.filename().wstring();
        if (!name.starts_with(L"pso_library_")) continue;
        if (path.extension() == L".tmp") {
            obsolete.push_back(path);
            continue;
        }
        if (path.extension() != L".plib" || name.starts_with(own_stem)) continue;
        PlibDiskHeader hdr{};
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) continue;
        DWORD got = 0;
        const bool read = ReadFile(file, &hdr, sizeof(hdr), &got, nullptr) && got == sizeof(hdr);
        CloseHandle(file);
        if (read && std::memcmp(hdr.magic, kPlibMagic, sizeof(kPlibMagic)) == 0 && hdr.version < kPlibVersion)
            obsolete.push_back(path);
    }
    for (const auto& path : obsolete) {
        std::filesystem::remove(path, ec);
        try {
            XSX_LOG_INFO("D3D12", "Removed obsolete native pipeline cache file " + path.filename().string());
        } catch (...) {
        }
    }
}

void RemoveObsoletePipelineFiles(const std::filesystem::path& dir, const std::wstring& own_stem) noexcept {
    try {
        RemoveObsoletePipelineFilesUnguarded(dir, own_stem);
    } catch (...) {
        // Cleanup only; a failure leaves the files for the next start.
    }
}

void* MapPipelineFile(HANDLE file, bool write, std::uint64_t size) noexcept {
    const HANDLE mapping = CreateFileMappingW(file, nullptr, write ? PAGE_READWRITE : PAGE_READONLY,
        static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr);
    if (!mapping) return nullptr;
    void* view = MapViewOfFile(mapping, write ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    return view;
}

std::uint64_t ComputeFnv1a64Plib(const void* data, std::size_t size) noexcept {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t h = 14695981039346656037ULL;
    for (std::size_t i = 0u; i < size; ++i) {
        h ^= p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

std::uint64_t SlowProgramKey(std::uint64_t program) noexcept {
    const std::uint64_t tagged[]{0xd2277ae310b129fdull, program};
    return ComputeFnv1a64Plib(tagged, sizeof(tagged));
}

// Native creation infers a missing topology from the MS. Pipeline libraries
// can require this inferred value explicitly even with the identical shader
// and root signature. Preserve the original key to recover existing entries.
std::vector<std::uint8_t> MeshStreamWithOutputTopology(const D3D12_PIPELINE_STATE_STREAM_DESC& desc) {
    const auto* bytes = static_cast<const std::uint8_t*>(desc.pPipelineStateSubobjectStream);
    if (!bytes) return {};
    D3D12_SHADER_BYTECODE mesh{};
    std::size_t topology_offset = desc.SizeInBytes;
    for (std::size_t pos = 0; pos < desc.SizeInBytes;) {
        const auto remaining = desc.SizeInBytes - pos;
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
        if (remaining < sizeof(type)) return {};
        std::memcpy(&type, bytes + pos, sizeof(type));
        const auto layout = GetSubobjectLayout(type);
        const auto stride = (layout.payload_offset + layout.payload_size + sizeof(void*) - 1) & ~(sizeof(void*) - 1);
        if (!layout.payload_size || stride > remaining) return {};
        const auto payload = pos + layout.payload_offset;
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS)
            std::memcpy(&mesh, bytes + payload, sizeof(mesh));
        if (type == D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY) {
            D3D12_PRIMITIVE_TOPOLOGY_TYPE explicit_topology{};
            std::memcpy(&explicit_topology, bytes + payload, sizeof(explicit_topology));
            if (explicit_topology != D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED) return {};
            topology_offset = payload;
        }
        pos += stride;
    }
    shader::ParsedShaderContainer parsed;
    if (!mesh.pShaderBytecode || !shader::ParseShaderContainer(mesh.pShaderBytecode, mesh.BytecodeLength,
            shader::ShaderStage::Mesh, parsed) || parsed.kind != shader::ContainerKind::NativeDesktopDxil ||
        parsed.stage != shader::ShaderStage::Mesh || (parsed.mesh_topology != 1 && parsed.mesh_topology != 2)) return {};
    const auto topology = parsed.mesh_topology == 1 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    std::vector<std::uint8_t> result(bytes, bytes + desc.SizeInBytes);
    if (topology_offset == desc.SizeInBytes) {
        struct alignas(void*) TopologySubobject { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; D3D12_PRIMITIVE_TOPOLOGY_TYPE value; };
        const TopologySubobject extra{D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, topology};
        result.resize(desc.SizeInBytes + sizeof(extra));
        std::memcpy(result.data() + desc.SizeInBytes, &extra, sizeof(extra));
    } else {
        std::memcpy(result.data() + topology_offset, &topology, sizeof(topology));
    }
    return result;
}

} // namespace

D3D12PsoLibrary::~D3D12PsoLibrary() noexcept {
    Shutdown();
}

void D3D12PsoLibrary::LoadSegmentLocked(const std::filesystem::path& path, bool legacy) noexcept {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER size{};
    const bool sized = GetFileSizeEx(file, &size) != FALSE;
    auto segment = std::make_shared<Segment>();
    if (sized && size.QuadPart > static_cast<LONGLONG>(sizeof(PlibDiskHeader)))
        segment->backing.reset(MapPipelineFile(file, false, 0));
    CloseHandle(file);
    if (!sized) return;
    // Why the segment is discarded; empty while it is usable.
    char reason[192]{};
    std::uint64_t fingerprint = 0;
    if (size.QuadPart <= static_cast<LONGLONG>(sizeof(PlibDiskHeader)))
        std::snprintf(reason, sizeof(reason), "size %lld holds no header", static_cast<long long>(size.QuadPart));
    if (segment->backing) {
        const auto* hdr = static_cast<const PlibDiskHeader*>(segment->backing.get());
        const auto bytes = static_cast<SIZE_T>(size.QuadPart) - sizeof(*hdr);
        const auto* data = reinterpret_cast<const BYTE*>(hdr + 1);
        const std::uint32_t version = legacy ? 1u : kPlibVersion;
        fingerprint = hdr->compiler_fingerprint;
        if (std::memcmp(hdr->magic, kPlibMagic, sizeof(kPlibMagic)) != 0) {
            const auto* magic = reinterpret_cast<const unsigned char*>(hdr->magic);
            std::snprintf(reason, sizeof(reason), "magic %02X %02X %02X %02X %02X %02X %02X %02X", magic[0], magic[1], magic[2],
                          magic[3], magic[4], magic[5], magic[6], magic[7]);
        } else if (hdr->version != version) {
            std::snprintf(reason, sizeof(reason), "version %u, expected %u", static_cast<unsigned>(hdr->version), version);
        } else if (hdr->luid_high != adapter_luid_.HighPart || hdr->luid_low != adapter_luid_.LowPart) {
            std::snprintf(reason, sizeof(reason), "adapter %08lX:%08lX, expected %08lX:%08lX",
                static_cast<unsigned long>(hdr->luid_high), static_cast<unsigned long>(hdr->luid_low),
                static_cast<unsigned long>(adapter_luid_.HighPart), static_cast<unsigned long>(adapter_luid_.LowPart));
        } else if (!hdr->payload_size || hdr->payload_size > bytes || hdr->index_bytes != bytes - hdr->payload_size ||
                   (legacy != (hdr->index_bytes == 0))) {
            std::snprintf(reason, sizeof(reason), "payload %llu and index %llu bytes in %llu",
                static_cast<unsigned long long>(hdr->payload_size), static_cast<unsigned long long>(hdr->index_bytes),
                static_cast<unsigned long long>(bytes));
        }
        // Cache namespaces from another compiler can still be used by that build.
        if (!reason[0] && hdr->compiler_fingerprint != compiler_fingerprint_ &&
            (native_stage_names_.empty() || !compatible_compilers_.contains(hdr->compiler_fingerprint)))
            std::snprintf(reason, sizeof(reason), "compiler fingerprint 0x%016llX is not this build's chain (AUD-22)",
                          static_cast<unsigned long long>(hdr->compiler_fingerprint));
        if (!reason[0]) {
            const auto hash = ComputeFnv1a64Plib(data, bytes);
            if (hash != hdr->payload_fnv1a64)
                std::snprintf(reason, sizeof(reason), "payload hash 0x%016llX, expected 0x%016llX",
                    static_cast<unsigned long long>(hash), static_cast<unsigned long long>(hdr->payload_fnv1a64));
        }
        if (!reason[0] && !legacy) {
            std::string_view names(reinterpret_cast<const char*>(data + hdr->payload_size), hdr->index_bytes);
            while (!names.empty()) {
                const auto end = names.find('\n');
                const auto name = names.substr(0, end);
                if (end == names.npos || !IsPipelineKeyName(name)) {
                    std::snprintf(reason, sizeof(reason), "index entry %zu '%.*s'", segment->keys.size(),
                        static_cast<int>((std::min)(name.size(), std::size_t{48})), name.data());
                    break;
                }
                segment->keys.emplace_back(name.begin(), name.end());
                names.remove_prefix(end + 1);
            }
        }
        if (!reason[0]) {
            const auto hr = device_->CreatePipelineLibrary(data, static_cast<SIZE_T>(hdr->payload_size), IID_PPV_ARGS(&segment->native));
            if (SUCCEEDED(hr)) {
                segment->persisted = true;
                segment->path = path;
                if (legacy) legacy_ = std::move(segment);
                else {
                    for (const auto& key : segment->keys) index_.insert_or_assign(key, segment);
                    segments_.push_back(std::move(segment));
                }
                return;
            }
            if (hr == E_INVALIDARG || hr == D3D12_ERROR_ADAPTER_NOT_FOUND || hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH) {
                std::snprintf(reason, sizeof(reason), "CreatePipelineLibrary hr=0x%08lX", static_cast<unsigned long>(hr));
            } else {
                char line[256]{};
                std::snprintf(line, sizeof(line), "Native pipeline cache %s kept but not opened: CreatePipelineLibrary hr=0x%08lX",
                              path.filename().string().c_str(), static_cast<unsigned long>(hr));
                XSX_LOG_WARN("D3D12", line);
            }
        }
    }
    if (reason[0]) {
        segment.reset();
        char line[384]{};
        std::snprintf(line, sizeof(line), "Discarding invalid native pipeline cache %s: %s (size %lld, fingerprint 0x%016llX)",
                      path.filename().string().c_str(), reason, static_cast<long long>(size.QuadPart),
                      static_cast<unsigned long long>(fingerprint));
        XSX_LOG_WARN("D3D12", line);
        std::error_code ec;
        std::filesystem::remove(path, ec);
        corrupt_resets_.fetch_add(1, std::memory_order_relaxed);
    }
}

void D3D12PsoLibrary::Initialize(ID3D12Device* dev,
                                 const std::filesystem::path& cache_dir,
                                 std::uint64_t compiler_fingerprint) noexcept {
    Shutdown();
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    dirty_.store(false, std::memory_order_relaxed);
    compiler_fingerprint_ = compiler_fingerprint;
    {
        std::lock_guard usage_lock(usage_mutex_);
        usage_path_.clear();
        known_programs_.clear();
        warmup_programs_.clear();
        scheduled_siblings_.clear();
        scheduled_shader_sets_.clear();
        first_costly_program_.clear();
    }
    if (!dev) return;

    native_stage_names_.clear();
    compatible_compilers_.clear();
    adapter_luid_ = StableAdapterIdentity(dev);
    if (!cache_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(cache_dir, ec);
        {
            std::lock_guard usage_lock(usage_mutex_);
            usage_path_ = cache_dir / L"pso_first_use.txt";
            std::ifstream used(usage_path_);
            for (std::string line; std::getline(used, line);) {
                std::uint64_t key = 0;
                const char* end = line.data() + line.size();
                const auto parsed = std::from_chars(line.data(), end, key, 16);
                if (parsed.ec == std::errc{} && parsed.ptr == end && key) known_programs_.insert(key);
            }
            warmup_programs_ = known_programs_;
        }
        wchar_t fname[96]{};
        auto generation = compiler_fingerprint_;
        for (;;) {
            swprintf_s(fname, L"native_stage_names_%016llx.tsv", static_cast<unsigned long long>(generation));
            std::ifstream names(cache_dir / fname);
            std::string header;
            if (!std::getline(names, header) || header.size() != 16) break;
            const auto end = header.data() + header.size();
            std::uint64_t predecessor = 0;
            const auto parsed = std::from_chars(header.data(), end, predecessor, 16);
            if (parsed.ec != std::errc{} || parsed.ptr != end || predecessor == compiler_fingerprint_ ||
                !compatible_compilers_.insert(predecessor).second) break;
            if (generation == compiler_fingerprint_) {
                for (std::string row; std::getline(names, row);) {
                    if (row.size() != 129 || row[64] != '\t' ||
                        row.find_first_not_of("0123456789abcdef\t") != std::string::npos ||
                        row.find('\t') != 64 || row.rfind('\t') != 64) continue;
                    native_stage_names_.emplace(row.substr(0, 64), row.substr(65));
                }
            }
            generation = predecessor;
        }
        swprintf_s(fname, L"pso_library_%08X_%08X.plib",
                   static_cast<unsigned>(adapter_luid_.HighPart),
                   static_cast<unsigned>(adapter_luid_.LowPart));
        plib_path_ = cache_dir / fname;
    } else {
        plib_path_.clear();
    }

    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&device_)))) return;
    if (!plib_path_.empty()) {
        LoadSegmentLocked(plib_path_, true);
        std::vector<std::filesystem::path> files;
        const auto prefix = plib_path_.stem().wstring() + L".segment-";
        std::error_code ec;
        for (std::filesystem::directory_iterator it(cache_dir, ec), end; it != end && !ec; it.increment(ec)) {
            const auto& path = it->path();
            if (path.extension() == L".plib" && path.filename().wstring().starts_with(prefix)) files.push_back(path);
        }
        std::sort(files.begin(), files.end());
        for (const auto& path : files) LoadSegmentLocked(path, false);
        RemoveObsoletePipelineFiles(cache_dir, plib_path_.stem().wstring());
        XSX_LOG_INFO("D3D12", "Native pipeline cache loaded " + std::to_string(index_.size()) +
            " indexed states, legacy library=" + (legacy_ ? "yes" : "no"));
        writer_wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    if (writer_wake_) {
        costly_checkpoint_.store(false, std::memory_order_relaxed);
        try {
            writer_ = std::jthread([this](std::stop_token stop) {
                auto previous = GetTickCount64();
                while (!stop.stop_requested()) {
                    const bool urgent = costly_checkpoint_.load(std::memory_order_acquire);
                    const auto deadline = previous + (urgent ? 1000 : 5000);
                    const auto now = GetTickCount64();
                    if (now < deadline) {
                        if (WaitForSingleObject(writer_wake_, static_cast<DWORD>(deadline - now)) == WAIT_FAILED) break;
                        continue;
                    }
                    costly_checkpoint_.store(false, std::memory_order_release);
                    (void)FlushToDisk(false);
                    previous = GetTickCount64();
                }
            });
        } catch (const std::system_error&) {
            XSX_LOG_WARN("D3D12", "Pipeline cache will be saved at shutdown");
        }
    }
}

PsoWarmup D3D12PsoLibrary::TakeWarmup(const PsoClassification& pipeline, std::uint64_t variant) noexcept {
    const auto program = pipeline.program_hash, family = pipeline.permutation_family, shaders = pipeline.pso_hash;
    if (!program) return PsoWarmup::None;
    std::lock_guard lock(usage_mutex_);
    const bool costly = known_programs_.contains(SlowProgramKey(program));
    if (costly) {
        LearnCostlyStageFamiliesLocked(pipeline);
        if (pipeline.source_family) warmup_programs_.insert(pipeline.source_family);
        if (pipeline.entry_family) {
            warmup_programs_.insert(pipeline.entry_family);
            const auto [it, inserted] = first_costly_program_.try_emplace(pipeline.entry_family, program);
            if (!inserted && it->second != program) warmup_programs_.insert(SlowProgramKey(pipeline.entry_family));
        }
    }
    const bool known_variant = variant && warmup_programs_.erase(variant) != 0;
    const bool known_shaders = shaders && warmup_programs_.erase(shaders) != 0;
    if (warmup_programs_.erase(program) || known_variant || known_shaders) {
        scheduled_shader_sets_.insert(shaders);
        if (family) warmup_programs_.insert(family);
        scheduled_siblings_.insert(program);
        if (known_variant) return costly ? PsoWarmup::CostlyPreviouslyBound : PsoWarmup::PreviouslyBound;
        return costly ? PsoWarmup::CostlyObserved : PsoWarmup::Observed;
    }
    // One native state per distinct translated shader set is enough to prepare
    // its DXIL and driver code. Previously bound full states keep higher priority.
    const bool costly_family = (pipeline.entry_family && warmup_programs_.contains(SlowProgramKey(pipeline.entry_family))) ||
        std::any_of(pipeline.stage_families.begin(), pipeline.stage_families.end(),
                    [this](auto key) { return key && known_programs_.contains(key); });
    if (shaders && (costly || costly_family) && scheduled_shader_sets_.insert(shaders).second)
        return PsoWarmup::CostlySibling;
    const bool related = (family && (warmup_programs_.contains(family) || known_programs_.contains(family))) ||
                         (pipeline.source_family && warmup_programs_.contains(pipeline.source_family)) ||
                         (pipeline.entry_family && warmup_programs_.contains(pipeline.entry_family));
    if (related && scheduled_siblings_.insert(program).second) return PsoWarmup::Sibling;
    return PsoWarmup::None;
}

void D3D12PsoLibrary::LearnCostlyStageFamiliesLocked(const PsoClassification& pipeline) noexcept {
    for (auto family : pipeline.stage_families) {
        if (!family || known_programs_.contains(family)) continue;
        const auto [it, inserted] = first_costly_program_.try_emplace(family, pipeline.program_hash);
        if (!inserted && it->second != pipeline.program_hash) RecordProgramUseLocked(family);
    }
}

bool D3D12PsoLibrary::RecordSlowBind(const PsoClassification& pipeline) noexcept {
    if (writer_wake_ && dirty_.load(std::memory_order_acquire) &&
        !costly_checkpoint_.exchange(true, std::memory_order_acq_rel)) {
        SetEvent(writer_wake_);
    }
    if (!pipeline.program_hash) return false;
    std::lock_guard lock(usage_mutex_);
    LearnCostlyStageFamiliesLocked(pipeline);
    if (!RecordProgramUseLocked(SlowProgramKey(pipeline.program_hash))) return false;
    RecordProgramUseLocked(pipeline.source_family);
    if (pipeline.entry_family && !RecordProgramUseLocked(pipeline.entry_family)) RecordProgramUseLocked(SlowProgramKey(pipeline.entry_family));
    return true;
}

bool D3D12PsoLibrary::RecordProgramUse(std::uint64_t program) noexcept {
    std::lock_guard lock(usage_mutex_);
    return RecordProgramUseLocked(program);
}

bool D3D12PsoLibrary::WasShaderSetBound(std::uint64_t pso_hash) noexcept {
    if (!pso_hash) return false;
    std::lock_guard lock(usage_mutex_);
    return known_programs_.contains(pso_hash);
}

bool D3D12PsoLibrary::RecordProgramUseLocked(std::uint64_t program) noexcept {
    if (!program || usage_path_.empty() || !known_programs_.insert(program).second) return false;
    std::ofstream(usage_path_, std::ios::app) << std::hex << program << '\n';
    return true;
}

void D3D12PsoLibrary::Shutdown() noexcept {
    if (writer_.joinable()) {
        writer_.request_stop();
        SetEvent(writer_wake_);
        writer_.join();
    }
    if (writer_wake_) {
        CloseHandle(writer_wake_);
        writer_wake_ = nullptr;
    }
    (void)FlushToDisk(false);
    std::unique_lock<std::shared_mutex> lk(rw_mutex_);
    active_.reset();
    legacy_.reset();
    index_.clear();
    segments_.clear();
    device_.Reset();
    plib_path_.clear();
}

std::wstring D3D12PsoLibrary::BuildPsoKeyName(std::uint64_t hash_lo, std::uint64_t hash_hi) noexcept {
    wchar_t buf[48]{};
    swprintf_s(buf, L"PSO_%016llX_%016llX",
               static_cast<unsigned long long>(hash_hi),
               static_cast<unsigned long long>(hash_lo));
    return std::wstring(buf);
}

bool D3D12PsoLibrary::IsPipelineKeyName(std::string_view name) noexcept {
    constexpr std::string_view hex = "0123456789ABCDEF";
    if (name.size() < 37 || !name.starts_with("PSO_") || name[20] != '_' ||
        name.substr(4, 16).find_first_not_of(hex) != name.npos || name.substr(21, 16).find_first_not_of(hex) != name.npos)
        return false;
    const auto suffix = name.substr(37);
    if (suffix.empty() || suffix == "_RL") return true;
    if (suffix.starts_with("_QSM")) {
        const auto version = suffix.substr(4);
        return !version.empty() && version.size() <= 8 && version.find_first_not_of("0123456789") == name.npos;
    }
    if (suffix.starts_with("_SM")) {
        const auto mask = suffix.substr(3);
        return mask.size() == 4 && mask.find_first_not_of(hex) == name.npos;
    }
    return false;
}

std::unique_lock<std::mutex> D3D12PsoLibrary::LockNativeBuild(const std::wstring& key) {
    std::mutex* entry;
    {
        std::lock_guard lock(keys_mutex_);
        entry = &native_keys_[key];
    }
    // The entry is stable across rehashes. Only identical keys serialize,
    // including the driver compilation and Store following a library miss.
    return std::unique_lock(*entry);
}

template<class Load>
ID3D12PipelineState* D3D12PsoLibrary::TryLoad(const std::wstring& key, const char* kind, Load&& load) noexcept {
    std::shared_ptr<Segment> indexed, legacy;
    {
        std::shared_lock lock(rw_mutex_);
        if (const auto it = index_.find(key); it != index_.end()) indexed = it->second;
        legacy = legacy_;
    }
    for (const auto& segment : {indexed, legacy}) {
        if (!segment) continue;
        std::shared_lock lock(segment->driver_mutex);
        ID3D12PipelineState* result = nullptr;
        const HRESULT hr = load(segment->native.Get(), &result);
        // PKT-31 (F-05/AUD-008): after a device loss every load fails with the loss code. Those are no refusals of a
        // stored description; counting them as such made the 926 "rejects" of the last world run (all
        // DXGI_ERROR_DEVICE_REMOVED after its TDR) look like a key defect. Logged once, not counted as rejects.
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DEVICE_RESET) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true)) {
                char msg[160]{};
                std::snprintf(msg, sizeof(msg), "Pipeline library loads fail after the device loss (hr=0x%08lX); not counted as refusals",
                              static_cast<unsigned long>(hr));
                XSX_LOG_WARN("D3D12", msg);
            }
            return nullptr;
        }
        if (segment == indexed) {
            // The key is in the index, so a refusal means the stored description differs: count each,
            // log the first eight. Hits are logged only with XSX_TRACE_NATIVE_CACHE.
            static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_NATIVE_CACHE", nullptr, 0) != 0;
            const bool hit = SUCCEEDED(hr) && result;
            const auto n = (hit ? indexed_hits_ : indexed_rejects_).fetch_add(1, std::memory_order_relaxed) + 1;
            if (!hit) xsx::GlobalTelemetry().plib_load_rejects.fetch_add(1, std::memory_order_relaxed);
            if (hit ? trace && (n <= 4 || (n & (n - 1)) == 0) : n <= 8) {
                char msg[192]{};
                std::snprintf(msg, sizeof(msg), "Indexed pipeline %s %s #%llu hr=0x%08lX key=%ls", kind,
                    hit ? "hit" : "rejected", static_cast<unsigned long long>(n), static_cast<unsigned long>(hr), key.c_str());
                if (hit) XSX_LOG_INFO("D3D12", msg);
                else XSX_LOG_WARN("D3D12", msg);
            }
        }
        if (SUCCEEDED(hr) && result) {
            hits_.fetch_add(1, std::memory_order_relaxed);
            xsx::GlobalTelemetry().plib_hits.fetch_add(1, std::memory_order_relaxed);
            return result;
        }
    }
    return nullptr;
}

ID3D12PipelineState* D3D12PsoLibrary::TryLoadGraphics(const std::wstring& key,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc) noexcept {
    return TryLoad(key, "graphics", [&](ID3D12PipelineLibrary1* lib, ID3D12PipelineState** pso) {
        return lib->LoadGraphicsPipeline(key.c_str(), &desc, IID_PPV_ARGS(pso));
    });
}

ID3D12PipelineState* D3D12PsoLibrary::TryLoadCompute(const std::wstring& key,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc) noexcept {
    return TryLoad(key, "compute", [&](ID3D12PipelineLibrary1* lib, ID3D12PipelineState** pso) {
        return lib->LoadComputePipeline(key.c_str(), &desc, IID_PPV_ARGS(pso));
    });
}

ID3D12PipelineState* D3D12PsoLibrary::TryLoadStream(const std::wstring& key,
        const D3D12_PIPELINE_STATE_STREAM_DESC& desc) noexcept {
    // A mesh stream without a topology is loaded with the topology its mesh shader outputs first;
    // the driver refuses the implicit form with E_INVALIDARG. Entries stored from the original
    // description are still reached through it afterwards.
    std::vector<std::uint8_t> normalized = MeshStreamWithOutputTopology(desc);
    const D3D12_PIPELINE_STATE_STREAM_DESC explicit_desc{normalized.size(), normalized.data()};
    return TryLoad(key, "stream", [&](ID3D12PipelineLibrary1* lib, ID3D12PipelineState** pso) {
        if (!normalized.empty()) {
            const auto hr = lib->LoadPipeline(key.c_str(), &explicit_desc, IID_PPV_ARGS(pso));
            if (hr != E_INVALIDARG) return hr;
        }
        return lib->LoadPipeline(key.c_str(), &desc, IID_PPV_ARGS(pso));
    });
}

bool D3D12PsoLibrary::Store(const std::wstring& key, ID3D12PipelineState* pso) noexcept {
    if (!pso || key.empty()) return false;
    std::unique_lock lock(rw_mutex_);
    if (!device_) return false;
    if (!active_) {
        auto segment = std::make_shared<Segment>();
        if (FAILED(device_->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&segment->native)))) return false;
        if (!plib_path_.empty()) {
            FILETIME ft{};
            GetSystemTimePreciseAsFileTime(&ft);
            wchar_t suffix[72]{};
            swprintf_s(suffix, L".segment-%08X%08X-%08X-%08X.plib", ft.dwHighDateTime,
                ft.dwLowDateTime, GetCurrentProcessId(), static_cast<UINT>(segments_.size()));
            segment->path = plib_path_.parent_path() / (plib_path_.stem().wstring() + suffix);
        }
        segments_.push_back(segment);
        active_ = std::move(segment);
    }
    if (FAILED(active_->native->StorePipeline(key.c_str(), pso))) return false;
    active_->keys.push_back(key);
    index_.insert_or_assign(key, active_);
    dirty_.store(true, std::memory_order_release);
    stores_.fetch_add(1, std::memory_order_relaxed);
    xsx::GlobalTelemetry().plib_stores.fetch_add(1, std::memory_order_relaxed);
    // Seal populated libraries instead of repeatedly serializing the entire
    // driver cache. A single large state can also fill a segment by itself.
    const auto count = active_->keys.size();
    if (count == 1 || count % 16 == 0) {
        if (!active_->path.empty() && active_->native->GetSerializedSize() >= (32ull << 20)) {
            active_.reset();
            if (writer_wake_) {
                costly_checkpoint_.store(true, std::memory_order_release);
                SetEvent(writer_wake_);
            }
        }
    }
    return true;
}

bool D3D12PsoLibrary::SaveSegment(Segment& segment) noexcept {
    std::string names;
    for (const auto& key : segment.keys) {
        for (const wchar_t c : key) names.push_back(static_cast<char>(c));
        names.push_back('\n');
    }
    if (names.empty() || names.size() > UINT_MAX) return false;
    auto temp = segment.path;
    temp += L".tmp";
    HANDLE file = INVALID_HANDLE_VALUE;
    FileView output{nullptr, ::UnmapViewOfFile};
    SIZE_T bytes = 0;
    HRESULT hr = E_FAIL;
    {
        // Other segments can serve first binds throughout this driver call.
        std::unique_lock lock(segment.driver_mutex);
        bytes = segment.native->GetSerializedSize();
        if (!bytes || bytes > (std::numeric_limits<SIZE_T>::max)() - sizeof(PlibDiskHeader) - names.size()) return false;
        file = CreateFileW(temp.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        output.reset(MapPipelineFile(file, true, sizeof(PlibDiskHeader) + bytes + names.size()));
        if (output) {
            auto* hdr = static_cast<PlibDiskHeader*>(output.get());
            *hdr = {};
            std::memcpy(hdr->magic, kPlibMagic, sizeof(kPlibMagic));
            hdr->version = kPlibVersion;
            hdr->luid_high = adapter_luid_.HighPart;
            hdr->luid_low = adapter_luid_.LowPart;
            hdr->index_bytes = static_cast<UINT>(names.size());
            hdr->compiler_fingerprint = compiler_fingerprint_;
            hdr->payload_size = bytes;
            hr = segment.native->Serialize(hdr + 1, bytes);
        }
    }
    bool saved = false;
    if (SUCCEEDED(hr)) {
        auto* hdr = static_cast<PlibDiskHeader*>(output.get());
        auto* data = reinterpret_cast<BYTE*>(hdr + 1);
        std::memcpy(data + bytes, names.data(), names.size());
        hdr->payload_fnv1a64 = ComputeFnv1a64Plib(data, bytes + names.size());
        saved = FlushViewOfFile(hdr, 0) && FlushFileBuffers(file);
    }
    output.reset();
    CloseHandle(file);
    if (!saved || !MoveFileExW(temp.c_str(), segment.path.c_str(), MOVEFILE_WRITE_THROUGH)) {
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        char msg[148]{};
        std::snprintf(msg, sizeof(msg), "Pipeline cache checkpoint failed (%zu bytes, hr=0x%08lX)", bytes, static_cast<unsigned long>(hr));
        XSX_LOG_WARN("D3D12", msg);
        return false;
    }
    return true;
}

bool D3D12PsoLibrary::FlushToDisk(bool force) noexcept {
    if (!force && !dirty_.load(std::memory_order_acquire)) return true;
    std::lock_guard write_order(flush_mutex_);
    std::vector<std::shared_ptr<Segment>> pending;
    {
        std::unique_lock lock(rw_mutex_);
        if (!device_ || plib_path_.empty() || FAILED(device_->GetDeviceRemovedReason())) return false;
        if (!dirty_.exchange(false, std::memory_order_acq_rel)) return true;
        active_.reset();
        for (const auto& segment : segments_)
            if (!segment->persisted && !segment->keys.empty()) pending.push_back(segment);
    }
    bool saved = true;
    for (const auto& segment : pending) {
        if (SaveSegment(*segment)) segment->persisted = true;
        else saved = false;
    }
    if (!saved) dirty_.store(true, std::memory_order_release);
    if (!pending.empty() && saved) {
        flushes_.fetch_add(1, std::memory_order_relaxed);
        xsx::GlobalTelemetry().plib_flushes.fetch_add(1, std::memory_order_relaxed);
    }
    return saved;
}

const std::string& D3D12PsoLibrary::NativeStageKey(const std::string& shader_cache_key) const noexcept {
    // These names only select candidates. Load*Pipeline always receives and
    // validates the actual translated shader bytecode and the complete descriptor.
    if (!native_stage_names_.empty()) {
        const auto it = native_stage_names_.find(shader_cache_key);
        if (it != native_stage_names_.end()) return it->second;
    }
    return shader_cache_key;
}

D3D12PsoLibraryStats D3D12PsoLibrary::GetStats() const noexcept {
    D3D12PsoLibraryStats st{};
    st.hits = hits_.load(std::memory_order_relaxed);
    st.stores = stores_.load(std::memory_order_relaxed);
    st.flushes = flushes_.load(std::memory_order_relaxed);
    st.corrupt_resets = corrupt_resets_.load(std::memory_order_relaxed);
    return st;
}

std::filesystem::path D3D12PsoLibrary::GetLibraryFilePath() const {
    std::shared_lock<std::shared_mutex> lk(rw_mutex_);
    return plib_path_;
}

// ---------------------------------------------------------------------------
// AsyncPsoCompilerPool
// ---------------------------------------------------------------------------

AsyncPsoCompilerPool::~AsyncPsoCompilerPool() noexcept {
    Shutdown();
}

void AsyncPsoCompilerPool::Start(std::uint32_t worker_count) noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    if (running_) return;
    if (worker_count == 0u) {
        const unsigned hw = (std::max)(2u, std::thread::hardware_concurrency());
        worker_count = (std::clamp)(hw / 2u, 2u, 8u);
    }
    stop_requested_ = false;
    previously_bound_queued_ = previously_bound_finished_ = 0;
    running_ = true;
    workers_.reserve(worker_count);
    for (std::uint32_t i = 0u; i < worker_count; ++i) {
        workers_.emplace_back([this]() { WorkerLoop(); });
    }
}

// AUD-22 (A22-01): a job can hold the last reference of its pipeline and through it of the device; releasing it on a
// worker destroys the device and with it this pool. Shutdown, then running on that worker, marks the thread, and the
// worker leaves its loop without touching the freed pool again.
thread_local bool t_worker_pool_released = false;

void AsyncPsoCompilerPool::Shutdown() noexcept {
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!running_) return;
        stop_requested_ = true;
        running_ = false;
        for (auto& q : queues_) q.clear();
        to_join.swap(workers_);
    }
    work_cv_.notify_all();
    idle_cv_.notify_all(); // AUD-22 (A22-08): WaitForIdle returns once the pool stops
    for (auto& t : to_join) {
        if (t.joinable()) {
            if (t.get_id() == std::this_thread::get_id()) {
                t.detach();
                t_worker_pool_released = true;
            } else {
                t.join();
            }
        }
    }
}

void AsyncPsoCompilerPool::Enqueue(AsyncPsoPriority prio, std::function<void()> task) noexcept {
    if (!task) return;
    const auto idx = static_cast<std::size_t>(prio);
    {
        std::unique_lock lk(mutex_);
        if (!running_) {
            lk.unlock();
            task();
            return;
        }
        if (prio == AsyncPsoPriority::PreviouslyBound || prio == AsyncPsoPriority::FirstBindGraphics) ++previously_bound_queued_;
        queues_[idx].push_back(std::move(task));
        queued_total_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().async_pso_queued.fetch_add(1u, std::memory_order_relaxed);
    }
    work_cv_.notify_one();
}

bool AsyncPsoCompilerPool::QueuesEmpty() const noexcept {
    return std::all_of(queues_.begin(), queues_.end(), [](const auto& queue) { return queue.empty(); });
}

void AsyncPsoCompilerPool::BeginBindWait() noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    ++bind_waiters_;
    if (running_ && !QueuesEmpty()) {
        held_bind_waits_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().async_pso_bind_holds.fetch_add(1u, std::memory_order_relaxed);
    }
}

void AsyncPsoCompilerPool::EndBindWait() noexcept {
    bool resume = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (bind_waiters_ > 0u) --bind_waiters_;
        resume = bind_waiters_ == 0u;
    }
    if (resume) work_cv_.notify_all();
}

void AsyncPsoCompilerPool::WaitForIdle() noexcept {
    std::unique_lock<std::mutex> lk(mutex_);
    idle_cv_.wait(lk, [this]() {
        return !running_ || (QueuesEmpty() && active_workers_ == 0u);
    });
}

void AsyncPsoCompilerPool::WorkerLoop() noexcept {
    (void)SetThreadDescription(GetCurrentThread(), L"XsxAsyncPsoWorker");
    for (;;) {
        std::function<void()> job;
        AsyncPsoPriority job_prio = AsyncPsoPriority::Graphics;
        bool below_normal = false;
        {
            std::unique_lock<std::mutex> lk(mutex_);
            // PKT-47 (DEC-228, Codex on run #10bc): while a bind waited, no worker took a job. Two title threads
            // binding back to back (189.5 of 189.5 s) thus idled the whole pool: its queue grew from 1,480 to 3,595
            // jobs while none completed, and every pipeline was built serially on a title thread. Now only speculative
            // prewarm jobs wait for the binds; the others run below normal thread priority while a bind waits, so the
            // binding thread still gets the CPU first.
            const std::size_t prewarm = static_cast<std::size_t>(AsyncPsoPriority::Prewarm);
            const auto takeable = [this, prewarm]() {
                for (std::size_t p = 0u; p < queues_.size(); ++p) {
                    if (!queues_[p].empty() && (p != prewarm || bind_waiters_ == 0u)) return true;
                }
                return false;
            };
            work_cv_.wait(lk, [this, &takeable]() { return stop_requested_ || takeable(); });
            if (stop_requested_ && QueuesEmpty()) {
                return;
            }
            for (std::size_t p = 0u; p < queues_.size(); ++p) {
                if (p == prewarm && bind_waiters_ != 0u) continue;
                if (!queues_[p].empty()) {
                    job = std::move(queues_[p].front());
                    queues_[p].pop_front();
                    job_prio = static_cast<AsyncPsoPriority>(p);
                    break;
                }
            }
            if (!job) continue;
            ++active_workers_;
            below_normal = job_prio == AsyncPsoPriority::Prewarm || bind_waiters_ != 0u;
        }

        SetThreadPriority(GetCurrentThread(), below_normal ? THREAD_PRIORITY_BELOW_NORMAL : THREAD_PRIORITY_NORMAL);

        // PKT-31 (R-06): an exception from a job (out of memory, a compiler error the job did not expect) left this
        // noexcept loop and ended the process through std::terminate. The pipeline stays unbuilt; its first bind
        // builds it on the binding thread (EnsurePsoMaterializedForBind), which reports a failure there. An exception
        // inside the build itself is caught by EnsurePsoMaterialized (AUD-31, A31-01); this handler sees the rest of
        // the job. Reporting allocates, so it is guarded too: out of memory here must not end the process either.
        char what[160]{};
        bool threw = false;
        try {
            job();
        } catch (const std::exception& e) {
            threw = true;
            strncpy_s(what, e.what(), _TRUNCATE);
        } catch (...) {
            threw = true;
        }
        if (threw) {
            failed_jobs_.fetch_add(1u, std::memory_order_relaxed);
            try {
                XSX_LOG_ERROR("D3D12", std::string("Async pipeline job threw: ") + (what[0] ? what : "non-standard exception") +
                                           "; its first bind builds it");
            } catch (...) {
                // The counter above records the failure.
            }
        }
        job = nullptr; // Freigabe etwaiger Pso/Device-Referenzen vor Idle-Signal!
        if (t_worker_pool_released) return; // the release destroyed the device and this pool (A22-01)

        completed_total_.fetch_add(1u, std::memory_order_relaxed);
        xsx::GlobalTelemetry().async_pso_completed.fetch_add(1u, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(mutex_);
            if (active_workers_ > 0u) --active_workers_;
            const bool history_job = job_prio == AsyncPsoPriority::PreviouslyBound ||
                                     job_prio == AsyncPsoPriority::FirstBindGraphics;
            if (history_job) ++previously_bound_finished_;
            static const bool trace = GetEnvironmentVariableW(L"XSX_TRACE_COLD_BINDS", nullptr, 0) != 0;
            if (trace && previously_bound_queued_) {
                const auto now = GetTickCount64();
                if (now - last_warmup_report_ >= 5000 ||
                    (history_job && previously_bound_finished_ == previously_bound_queued_)) {
                    last_warmup_report_ = now;
                    XSX_LOG_INFO("D3D12", "Previously bound pipeline jobs " + std::to_string(previously_bound_finished_) +
                        "/" + std::to_string(previously_bound_queued_));
                }
            }
            if (QueuesEmpty() && active_workers_ == 0u) {
                idle_cv_.notify_all();
            }
        }
    }
}

} // namespace xsx::d3d
