#include "shader/dxc_compiler.h"
#include "common/logger.h"

#include <unknwn.h>
#include <windows.h>
#include <dxcapi.h>

#include <algorithm>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace xsx::shader {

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

DxcModules& GetDxcModules() noexcept {
    static DxcModules m;
    return m;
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

    // Windows Kits 10 x64 Binaries absteigend durchsuchen (z. B. 10.0.26100.0)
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

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), w.data(), n);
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

} // namespace

DxilCompileResult CompileHlslToSignedDxil(const std::string& hlsl_source,
                                          const std::string& entry_point,
                                          ShaderStage stage,
                                          std::uint32_t max_sm_minor) noexcept {
    DxilCompileResult res{};
    EnsureDxcLoaded();
    auto& m = GetDxcModules();
    if (!m.dxc_create) {
        res.errors = "dxcompiler.dll konnte nicht geladen werden";
        return res;
    }

    std::uint32_t sm_minor = (std::min<std::uint32_t>)(6u, (std::max<std::uint32_t>)(0u, max_sm_minor));
    if (stage == ShaderStage::Mesh || stage == ShaderStage::Amplification) {
        sm_minor = (std::max<std::uint32_t>)(5u, sm_minor);
    }
    const char* prefix = ShaderStageName(stage);
    if (stage == ShaderStage::Unknown) prefix = "cs";
    res.target_profile = std::string(prefix) + "_6_" + std::to_string(sm_minor);

    IDxcUtils* utils = nullptr;
    IDxcCompiler3* compiler = nullptr;
    HRESULT hr = m.dxc_create(CLSID_DxcUtils, IID_PPV_ARGS(&utils));
    if (SUCCEEDED(hr)) hr = m.dxc_create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler));
    if (FAILED(hr) || !utils || !compiler) {
        if (compiler) compiler->Release();
        if (utils) utils->Release();
        res.errors = "DxcCreateInstance fuer Utils/Compiler fehlgeschlagen";
        return res;
    }

    IDxcBlobEncoding* src_blob = nullptr;
    hr = utils->CreateBlob(hlsl_source.data(), static_cast<UINT32>(hlsl_source.size()), DXC_CP_UTF8, &src_blob);
    if (FAILED(hr) || !src_blob) {
        compiler->Release();
        utils->Release();
        res.errors = "CreateBlob fehlgeschlagen";
        return res;
    }

    const std::wstring w_entry = ToWide(entry_point);
    const std::wstring w_target = ToWide(res.target_profile);
    // Abgestuftes Optimierungsprofil nach HLSL-Quellgroesse:
    // - <= 96 KiB (Normal-Shader): -O2 (volle Optimierung)
    // - 96..256 KiB (grosse Shader): -O1 (SROA/Mem2Reg/InstCombine ohne GVN-Blowup)
    // - > 256 KiB (Raytracing-/Uber-Shader mit >10k Befehlen): -O0 (vermeidet Minuten-Hangs in InstCombine)
    const wchar_t* opt_flag = (hlsl_source.size() > 256u * 1024u)
                                  ? L"-O0"
                                  : ((hlsl_source.size() > 96u * 1024u) ? L"-O1" : L"-O2");
    const wchar_t* args[] = {
        L"-E", w_entry.c_str(),
        L"-T", w_target.c_str(),
        opt_flag,
        L"-HV", L"2021"
    };

    DxcBuffer src_buf{};
    src_buf.Ptr = src_blob->GetBufferPointer();
    src_buf.Size = src_blob->GetBufferSize();
    src_buf.Encoding = DXC_CP_UTF8;

    IDxcResult* compile_res = nullptr;
    hr = compiler->Compile(&src_buf, args, static_cast<UINT32>(std::size(args)), nullptr, IID_PPV_ARGS(&compile_res));
    src_blob->Release();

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
    compiler->Release();
    utils->Release();

    // Retail DXIL-Signierung ueber dxil.dll erzwingen, falls DXBC HASH noch null oder Validator verfuegbar
    if (res.success && m.dxil_create) {
        IDxcValidator* validator = nullptr;
        if (SUCCEEDED(m.dxil_create(CLSID_DxcValidator, IID_PPV_ARGS(&validator))) && validator) {
            InPlaceDxilBlob in_place(res.bytecode);
            IDxcOperationResult* val_res = nullptr;
            if (SUCCEEDED(validator->Validate(&in_place, DxcValidatorFlags_InPlaceEdit, &val_res)) && val_res) {
                HRESULT vhr = E_FAIL;
                if (SUCCEEDED(val_res->GetStatus(&vhr)) && SUCCEEDED(vhr)) {
                    res.signed_dxil = true;
                }
                val_res->Release();
            }
            validator->Release();
        }
    } else if (res.success && res.bytecode.size() >= 20u) {
        res.signed_dxil = true;
    }

    if (!res.success && !res.errors.empty()) {
        XSX_LOG_ERROR("xsx_shader", "DXC-Kompilierung fehlgeschlagen: " + res.errors);
    }
    return res;
}

} // namespace xsx::shader
