#include "shader/dxc_compiler.h"
#include "common/logger.h"
#include "shader/shader_cache.h"

#include <unknwn.h>
#include <windows.h>
#include <dxcapi.h>
#include <process.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

namespace xsx::shader {

static DxilCompileResult CompileOnCurrentStack(std::string_view hlsl_source, std::string_view entry_point,
                                               ShaderStage stage, std::uint32_t max_sm_minor) noexcept;

namespace {

using PfnDxcCreateInstance = HRESULT(WINAPI*)(REFCLSID rclsid, REFIID riid, LPVOID* ppv);

struct DxcModules {
    std::mutex mutex;
    HMODULE dxil_mod = nullptr;
    HMODULE dxc_mod = nullptr;
    PfnDxcCreateInstance dxil_create = nullptr;
    PfnDxcCreateInstance dxc_create = nullptr;
    bool initialized = false;
};

struct PooledDxcWorker {
    IDxcUtils* utils = nullptr;
    IDxcCompiler3* compiler = nullptr;
    IDxcValidator* validator = nullptr;
};

// Absichtlich destruktorfreier Checkout-Pool (No-Destructor-Singleton):
// Jeder parallele Compiler-Thread erhaelt exklusiv seine eigene persistente IDxcCompiler3-Instanz
// ohne DxcCreateInstance-Overhead pro Shader, und beim Prozessende (ExitProcess / LdrShutdownProcess)
// wird kein COM-Release() mehr in bereits heruntergefahrene DXC-TLS-Strukturen aufgerufen.
struct DxcWorkerPool {
    std::mutex mutex;
    std::vector<PooledDxcWorker> idle;
    std::atomic<std::uint64_t> created_count{0};
};

DxcWorkerPool& GetDxcWorkerPool() noexcept {
    static DxcWorkerPool* pool = new DxcWorkerPool();
    return *pool;
}

DxcModules& GetDxcModules() noexcept {
    static DxcModules* m = new DxcModules();
    return *m;
}

std::filesystem::path GetModuleDir() noexcept {
    wchar_t buf[MAX_PATH]{};
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&GetDxcModules), &self);
    const DWORD len = GetModuleFileNameW(self, buf, MAX_PATH);
    return std::filesystem::path(std::wstring(buf, len)).parent_path();
}

void EnsureDxcLoaded() noexcept {
    auto& m = GetDxcModules();
    std::lock_guard<std::mutex> lock(m.mutex);
    if (m.initialized) return;
    m.initialized = true;

    std::vector<std::filesystem::path> search_dirs;
    search_dirs.push_back(GetModuleDir());

    const std::filesystem::path kits_bin(LR"(C:\Program Files (x86)\Windows Kits\10\bin)");
    std::error_code ec;
    if (std::filesystem::exists(kits_bin, ec)) {
        std::vector<std::filesystem::path> vers;
        for (const auto& ent : std::filesystem::directory_iterator(kits_bin, ec)) {
            if (ent.is_directory(ec) && std::filesystem::exists(ent.path() / L"x64" / L"dxcompiler.dll", ec)) {
                vers.push_back(ent.path() / L"x64");
            }
        }
        std::sort(vers.begin(), vers.end(), std::greater<>{});
        for (const auto& v : vers) search_dirs.push_back(v);
    }

    for (const auto& dir : search_dirs) {
        const auto p_dxil = dir / L"dxil.dll";
        const auto p_dxc = dir / L"dxcompiler.dll";
        if (std::filesystem::exists(p_dxc, ec)) {
            if (!m.dxil_mod && std::filesystem::exists(p_dxil, ec)) {
                m.dxil_mod = LoadLibraryW(p_dxil.c_str());
            }
            m.dxc_mod = LoadLibraryW(p_dxc.c_str());
            if (m.dxc_mod) break;
        }
    }
    if (!m.dxil_mod) m.dxil_mod = LoadLibraryW(L"dxil.dll");
    if (!m.dxc_mod) m.dxc_mod = LoadLibraryW(L"dxcompiler.dll");

    if (m.dxil_mod) {
        m.dxil_create = reinterpret_cast<PfnDxcCreateInstance>(GetProcAddress(m.dxil_mod, "DxcCreateInstance"));
    }
    if (m.dxc_mod) {
        m.dxc_create = reinterpret_cast<PfnDxcCreateInstance>(GetProcAddress(m.dxc_mod, "DxcCreateInstance"));
    }
}

PooledDxcWorker AcquireDxcWorker() noexcept {
    EnsureDxcLoaded();
    auto& pool = GetDxcWorkerPool();
    {
        std::lock_guard<std::mutex> lk(pool.mutex);
        if (!pool.idle.empty()) {
            PooledDxcWorker w = pool.idle.back();
            pool.idle.pop_back();
            return w;
        }
    }
    PooledDxcWorker w{};
    auto& m = GetDxcModules();
    if (m.dxc_create) {
        if (SUCCEEDED(m.dxc_create(CLSID_DxcUtils, IID_PPV_ARGS(&w.utils))) && w.utils) {
            if (SUCCEEDED(m.dxc_create(CLSID_DxcCompiler, IID_PPV_ARGS(&w.compiler))) && w.compiler) {
                pool.created_count.fetch_add(1u, std::memory_order_relaxed);
            } else {
                w.utils->Release();
                w.utils = nullptr;
            }
        }
    }
    if (w.compiler && m.dxil_create) {
        (void)m.dxil_create(CLSID_DxcValidator, IID_PPV_ARGS(&w.validator));
    }
    return w;
}

void ReturnDxcWorker(PooledDxcWorker w) noexcept {
    if (!w.compiler || !w.utils) return;
    auto& pool = GetDxcWorkerPool();
    std::lock_guard<std::mutex> lk(pool.mutex);
    pool.idle.push_back(w);
}

std::wstring ToWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

class InPlaceDxilBlob final : public IDxcBlob {
public:
    explicit InPlaceDxilBlob(std::vector<std::uint8_t>& buf) : buf_(buf) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDxcBlob)) {
            *ppv = static_cast<IDxcBlob*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++ref_; }
    ULONG STDMETHODCALLTYPE Release() override { return --ref_; }
    LPVOID STDMETHODCALLTYPE GetBufferPointer() override { return buf_.data(); }
    SIZE_T STDMETHODCALLTYPE GetBufferSize() override { return buf_.size(); }

private:
    std::vector<std::uint8_t>& buf_;
    ULONG ref_ = 1;
};

std::string HashModuleFile(HMODULE mod) {
    if (!mod) return "none";
    wchar_t path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
    if (len == 0u || len >= MAX_PATH) return "unknown";
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "unreadable";
    LARGE_INTEGER size{};
    std::vector<std::uint8_t> bytes;
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart <= 256LL * 1024LL * 1024LL) {
        bytes.resize(static_cast<std::size_t>(size.QuadPart));
        DWORD read = 0;
        if (!ReadFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) bytes.clear();
    }
    CloseHandle(h);
    if (bytes.empty()) return "unreadable";
    return Sha256ToHex(ComputeSha256(bytes.data(), bytes.size()));
}

// Identity of the loaded compiler and validator binaries. A different dxcompiler.dll or
// dxil.dll produces different DXIL or signatures from the same HLSL.
const std::string& DxcBinaryIdentity() {
    static const std::string identity = [] {
        EnsureDxcLoaded();
        const auto& m = GetDxcModules();
        return "dxcompiler=" + HashModuleFile(m.dxc_mod) + ";dxil=" + HashModuleFile(m.dxil_mod);
    }();
    return identity;
}

struct LargeStackCompileJob {
    std::string_view source;
    std::string_view entry;
    ShaderStage stage = ShaderStage::Unknown;
    std::uint32_t minor = 6u;
    DxilCompileResult result;
    bool done = false;
};

// DXC recurses over expression trees. Guest threads and fibers can have much smaller stacks
// than the standalone compiler, so compilation runs on persistent threads that reserve 32 MiB.
// The pool is intentionally never destroyed: threads end with the process.
class LargeStackCompileThreads {
public:
    static constexpr unsigned kStackReserve = 32u * 1024u * 1024u;

    static LargeStackCompileThreads& Get() noexcept {
        static LargeStackCompileThreads* pool = new LargeStackCompileThreads();
        return *pool;
    }

    bool Run(LargeStackCompileJob& job) {
        std::unique_lock lock(mutex_);
        queue_.push_back(&job);
        if (queue_.size() > idle_ && threads_ < max_threads_) Spawn();
        if (threads_ == 0u) {
            queue_.pop_back();
            return false;
        }
        work_cv_.notify_one();
        done_cv_.wait(lock, [&job] { return job.done; });
        return true;
    }

private:
    LargeStackCompileThreads() noexcept
        : max_threads_((std::max)(4u, std::thread::hardware_concurrency())) {}

    void Spawn() {
        auto* handle = reinterpret_cast<HANDLE>(
            _beginthreadex(nullptr, kStackReserve, &ThreadMain, this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
        if (!handle) return;
        CloseHandle(handle);
        ++threads_;
        ++idle_;
    }

    static unsigned __stdcall ThreadMain(void* context) {
        auto& self = *static_cast<LargeStackCompileThreads*>(context);
        SetThreadDescription(GetCurrentThread(), L"XsxShaderCompiler");
        std::unique_lock lock(self.mutex_);
        for (;;) {
            self.work_cv_.wait(lock, [&self] { return !self.queue_.empty(); });
            LargeStackCompileJob* job = self.queue_.front();
            self.queue_.pop_front();
            --self.idle_;
            lock.unlock();
            DxilCompileResult result = CompileOnCurrentStack(job->source, job->entry, job->stage, job->minor);
            lock.lock();
            job->result = std::move(result);
            job->done = true;
            ++self.idle_;
            self.done_cv_.notify_all();
        }
    }

    std::mutex mutex_;
    std::condition_variable work_cv_;
    std::condition_variable done_cv_;
    std::deque<LargeStackCompileJob*> queue_;
    unsigned threads_ = 0u;
    unsigned idle_ = 0u;
    const unsigned max_threads_;
};

} // namespace

const std::string& DxcCompilerIdentity() { return DxcBinaryIdentity(); }

const wchar_t* SelectDxcOptimizationFlag(std::size_t hlsl_bytes, ShaderStage stage) noexcept {
    // PKT-50 (DEC-229, Hydrogen's measurement on the shaders that stalled the world load): the NVIDIA compiler's
    // time grows steeply with DXIL size (359 KiB -> 9.5 s, 886 KiB -> 27.5 s, 1037 KiB -> 49 s at a first bind).
    // -O1 halves the DXIL of compute shaders with 0.4-1.1 MiB HLSL (-43 % to -52 %) for 1-7 s more DXC, once (the
    // DXIL is cached). Pixel shaders of that size stay at -O0 for now: their DXC time grew 5.7x (PS_DeferredPed,
    // 5.2 s -> 29.7 s) until the _tgt structuring is fixed. Above 1.25 MiB DXC -O1 runs for minutes (d06957c6,
    // 2.5 MB: 320 s), so those stay at -O0.
    const bool compute = stage == ShaderStage::Compute || stage == ShaderStage::Unknown;
    if (compute && hlsl_bytes > 256u * 1024u && hlsl_bytes <= 1280u * 1024u) return L"-O1";
    return (hlsl_bytes > 256u * 1024u) ? L"-O0" : ((hlsl_bytes > 96u * 1024u) ? L"-O1" : L"-O2");
}

std::string DxcTargetProfile(ShaderStage stage, std::uint32_t max_sm_minor) {
    std::uint32_t sm_minor = (std::min<std::uint32_t>)(6u, max_sm_minor);
    if (stage == ShaderStage::Mesh || stage == ShaderStage::Amplification) {
        sm_minor = (std::max<std::uint32_t>)(5u, sm_minor);
    }
    const char* prefix = ShaderStageName(stage);
    if (stage == ShaderStage::Unknown) prefix = "cs";
    return std::string(prefix) + "_6_" + std::to_string(sm_minor);
}

std::string DescribeDxcInvocation(std::size_t hlsl_bytes, std::string_view entry_point,
                                  ShaderStage stage, std::uint32_t max_sm_minor) {
    const wchar_t* opt = SelectDxcOptimizationFlag(hlsl_bytes, stage);
    std::string opt_narrow;
    for (const wchar_t* c = opt; *c; ++c) opt_narrow.push_back(static_cast<char>(*c));
    return DxcBinaryIdentity() + ";-E " + std::string(entry_point) + " -T " + DxcTargetProfile(stage, max_sm_minor) +
           " " + opt_narrow + " -HV 2021";
}

ThreadLocalDxcCompiler::ThreadLocalDxcCompiler() noexcept = default;
ThreadLocalDxcCompiler::~ThreadLocalDxcCompiler() noexcept = default;

ThreadLocalDxcCompiler& ThreadLocalDxcCompiler::GetForCurrentThread() noexcept {
    static ThreadLocalDxcCompiler singleton;
    return singleton;
}

std::uint64_t ThreadLocalDxcCompiler::GetCompilerInstancesCreated() noexcept {
    return GetDxcWorkerPool().created_count.load(std::memory_order_relaxed);
}

static DxilCompileResult CompileOnCurrentStack(std::string_view hlsl_source, std::string_view entry_point,
                                               ShaderStage stage, std::uint32_t max_sm_minor) noexcept {
    DxilCompileResult res{};
    PooledDxcWorker w = AcquireDxcWorker();
    if (!w.compiler || !w.utils) {
        res.errors = "dxcompiler.dll Worker-Instanz konnte nicht initialisiert werden";
        return res;
    }

    res.target_profile = DxcTargetProfile(stage, max_sm_minor);

    const std::wstring w_entry = ToWide(entry_point);
    const std::wstring w_target = ToWide(res.target_profile);
    const wchar_t* opt_flag = SelectDxcOptimizationFlag(hlsl_source.size(), stage);
    const wchar_t* args[] = {
        L"-E", w_entry.c_str(),
        L"-T", w_target.c_str(),
        opt_flag,
        L"-HV", L"2021"
    };

    DxcBuffer src_buf{};
    src_buf.Ptr = hlsl_source.data();
    src_buf.Size = hlsl_source.size();
    src_buf.Encoding = DXC_CP_UTF8;

    IDxcResult* compile_res = nullptr;
    const HRESULT hr = w.compiler->Compile(&src_buf, args, static_cast<UINT32>(std::size(args)),
                                           nullptr, IID_PPV_ARGS(&compile_res));
    if (SUCCEEDED(hr) && compile_res) {
        IDxcBlobUtf8* err_blob = nullptr;
        if (SUCCEEDED(compile_res->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err_blob), nullptr)) && err_blob) {
            if (err_blob->GetStringLength() > 0) {
                res.errors.assign(err_blob->GetStringPointer(), err_blob->GetStringLength());
            }
            err_blob->Release();
        }

        HRESULT status_hr = E_FAIL;
        compile_res->GetStatus(&status_hr);
        if (SUCCEEDED(status_hr)) {
            IDxcBlob* obj = nullptr;
            if (SUCCEEDED(compile_res->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr)) && obj &&
                obj->GetBufferSize() > 0u) {
                const auto* ptr = static_cast<const std::uint8_t*>(obj->GetBufferPointer());
                res.bytecode.assign(ptr, ptr + obj->GetBufferSize());
                res.success = true;
            }
            if (obj) obj->Release();
        }
    }
    if (compile_res) compile_res->Release();

    if (res.success && w.validator) {
        InPlaceDxilBlob in_place(res.bytecode);
        IDxcOperationResult* val_res = nullptr;
        if (SUCCEEDED(w.validator->Validate(&in_place, DxcValidatorFlags_InPlaceEdit, &val_res)) && val_res) {
            HRESULT vhr = E_FAIL;
            if (SUCCEEDED(val_res->GetStatus(&vhr)) && SUCCEEDED(vhr)) {
                res.signed_dxil = true;
            }
            val_res->Release();
        }
    } else if (res.success && res.bytecode.size() >= 20u) {
        res.signed_dxil = true;
    }

    ReturnDxcWorker(w);

    if (!res.success && !res.errors.empty()) {
        XSX_LOG_ERROR("xsx_shader", "DXC-Kompilierung fehlgeschlagen: " + res.errors);
    }
    return res;
}

DxilCompileResult ThreadLocalDxcCompiler::Compile(std::string_view source, std::string_view entry,
                                                  ShaderStage stage, std::uint32_t minor) noexcept {
    constexpr std::uintptr_t reserve = LargeStackCompileThreads::kStackReserve;
    MEMORY_BASIC_INFORMATION stack{};
    if (VirtualQuery(&stack, &stack, sizeof(stack)) &&
        reinterpret_cast<std::uintptr_t>(&stack) - reinterpret_cast<std::uintptr_t>(stack.AllocationBase) >= reserve / 2)
        return CompileOnCurrentStack(source, entry, stage, minor);
    LargeStackCompileJob job{source, entry, stage, minor, {}, false};
    try {
        if (LargeStackCompileThreads::Get().Run(job)) return std::move(job.result);
    } catch (const std::system_error&) {
    }
    job.result.errors = "Could not start a shader compiler thread";
    return std::move(job.result);
}

DxilCompileResult CompileHlslToSignedDxil(const std::string& hlsl_source,
                                          const std::string& entry_point,
                                          ShaderStage stage,
                                          std::uint32_t max_sm_minor) noexcept {
    return ThreadLocalDxcCompiler::GetForCurrentThread().Compile(hlsl_source, entry_point, stage, max_sm_minor);
}

} // namespace xsx::shader
