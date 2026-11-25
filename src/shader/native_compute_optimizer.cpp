#include "shader/native_compute_optimizer.h"
#include <unknwn.h>
#include <windows.h>
#include <dxcapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace xsx::shader {
namespace {
using Microsoft::WRL::ComPtr;
using Bytes = std::span<const std::uint8_t>;
using Digest = std::array<std::uint8_t, 32>;
constexpr std::array passes{L"-mem2reg", L"-simplifycfg", L"-early-cse", L"-dce", L"-globaldce", L"-strip-dead-prototypes"};

// The signed native variant is derived from exact DXIL, independently of the
// guest compiler's metadata and warm-up predictions.
enum class ProgramKind : UINT { Pixel = 0, Compute = 5 };

Digest CacheKey(Bytes source, const Digest& compiler, const Digest& validator, ProgramKind kind) {
    const auto input = ComputeSha256(source.data(), source.size());
    std::string recipe = kind == ProgramKind::Compute ? "xsx-native-compute-v1" : "xsx-native-pixel-v1";
    for (const auto* pass : passes) {
        recipe.push_back(' ');
        for (; *pass; ++pass) recipe.push_back(static_cast<char>(*pass));
    }
    recipe.append(reinterpret_cast<const char*>(compiler.data()), compiler.size());
    recipe.append(reinterpret_cast<const char*>(validator.data()), validator.size());
    recipe.append(reinterpret_cast<const char*>(input.data()), input.size());
    return ComputeSha256(recipe.data(), recipe.size());
}

UINT U32(Bytes bytes, std::size_t off) {
    UINT value;
    std::memcpy(&value, bytes.data() + off, sizeof(value));
    return value;
}
constexpr UINT Tag(const char (&s)[5]) {
    return UINT(s[0]) | (UINT(s[1]) << 8) | (UINT(s[2]) << 16) | (UINT(s[3]) << 24);
}

using Parts = std::array<Bytes, 7>;
constexpr std::array kinds{Tag("SFI0"), Tag("ISG1"), Tag("OSG1"), Tag("PSV0"), Tag("STAT"), Tag("HASH"), Tag("DXIL")};

bool StandardParts(Bytes blob, Parts& parts, ProgramKind kind) {
    if (blob.size() < 32 || U32(blob, 0) != Tag("DXBC") || U32(blob, 24) != blob.size()) return false;
    const auto count = U32(blob, 28);
    if (count > kinds.size() || count > (blob.size() - 32) / 4) return false;
    for (UINT i = 0; i < count; ++i) {
        const auto off = U32(blob, 32 + 4 * i);
        if (off < 32 + 4 * count || off > blob.size() - 8) return false;
        const auto size = U32(blob, off + 4);
        if (!size || size > blob.size() - off - 8) return false;
        const auto it = std::find(kinds.begin(), kinds.end(), U32(blob, off));
        if (it == kinds.end()) return false; // Embedded roots, debug or proprietary chunks stay in the original container.
        auto& part = parts[it - kinds.begin()];
        if (!part.empty()) return false;
        part = blob.subspan(off + 8, size);
    }
    const auto program = parts.back();
    return !parts[0].empty() && !parts[1].empty() && !parts[2].empty() && !parts[3].empty() &&
        program.size() >= 24 && (U32(program, 0) >> 16) == static_cast<UINT>(kind) && U32(program, 8) == Tag("DXIL");
}

struct Tools {
    DxcCreateInstanceProc compiler{}, signer{};
    Digest compiler_id{}, signer_id{};
    Tools() {
        HMODULE self{};
        wchar_t path[MAX_PATH]{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&CacheKey), &self) || !GetModuleFileNameW(self, path, MAX_PATH)) return;
        const auto dir = std::filesystem::path(path).parent_path();
        const auto load = [&](const wchar_t* name, Digest& digest) -> DxcCreateInstanceProc {
            HMODULE module{};
            if (!GetModuleHandleExW(0, name, &module)) module = LoadLibraryW((dir / name).c_str());
            const auto length = module ? GetModuleFileNameW(module, path, MAX_PATH) : 0;
            if (!length || length >= MAX_PATH) return nullptr;
            // Different DXC builds emit different DXIL for the same pass names.
            // Fingerprint the actually loaded toolchain only once per process.
            std::ifstream file(std::filesystem::path(path), std::ios::binary | std::ios::ate);
            const std::streamoff size = file.tellg();
            if (size <= 0 || size > 256 * 1024 * 1024) return nullptr;
            std::vector<std::uint8_t> contents(static_cast<size_t>(size));
            if (!file.seekg(0).read(reinterpret_cast<char*>(contents.data()), size)) return nullptr;
            digest = ComputeSha256(contents.data(), contents.size());
            return reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
        };
        compiler = load(L"dxcompiler.dll", compiler_id);
        signer = load(L"dxil.dll", signer_id);
    }
};

bool Succeeded(IDxcOperationResult* result) {
    HRESULT status{};
    return result && SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status);
}

bool Compatible(const Parts& original, Bytes candidate, ProgramKind kind) {
    Parts optimized{};
    if (!StandardParts(candidate, optimized, kind)) return false;
    for (std::size_t i = 0; i < 4; ++i)
        if (!std::ranges::equal(original[i], optimized[i])) return false;
    return U32(original.back(), 0) == U32(optimized.back(), 0);
}

bool Sign(IDxcUtils* utils, IDxcValidator* validator, std::vector<std::uint8_t>& bytes) {
    ComPtr<IDxcBlobEncoding> blob;
    if (FAILED(utils->CreateBlobFromPinned(bytes.data(), static_cast<UINT>(bytes.size()), DXC_CP_ACP, &blob))) return false;
    std::fill_n(bytes.begin() + 4, 16, std::uint8_t{});
    ComPtr<IDxcOperationResult> validation;
    return SUCCEEDED(validator->Validate(blob.Get(), DxcValidatorFlags_InPlaceEdit, &validation)) && Succeeded(validation.Get()) &&
        std::any_of(bytes.begin() + 4, bytes.begin() + 20, [](auto b) { return b != 0; });
}

std::shared_ptr<const NativeShaderBinary> NativeVariant(ShaderDiskCache& cache, Bytes original,
                                                      ProgramKind kind, bool prepare_if_missing) try {
    Parts input{};
    if (!StandardParts(original, input, kind)) return {};
    static const Tools tools;
    if (!tools.compiler || !tools.signer) return {};
    const auto source_recipe = CacheKey(original, tools.compiler_id, tools.signer_id, kind);
    const auto key = Sha256ToHex(source_recipe);
    // Most PSOs also share a PipelineStage. Serialize independently interned
    // sources which produce the same DXIL before looking up and filling the cache.
    static std::array<std::mutex, 32> locks;
    std::lock_guard lock(locks[source_recipe[0] % locks.size()]);
    std::vector<std::uint8_t> bytes;
    bool hit = cache.Lookup(key, bytes) && bytes.size() > source_recipe.size() &&
        std::equal(source_recipe.rbegin(), source_recipe.rend(), bytes.rbegin());
    if (!hit && !prepare_if_missing) return {};
    ComPtr<IDxcUtils> utils;
    ComPtr<IDxcValidator> validator;
    if (FAILED(tools.compiler(CLSID_DxcUtils, IID_PPV_ARGS(&utils))) ||
        FAILED(tools.signer(CLSID_DxcValidator, IID_PPV_ARGS(&validator)))) return {};
    if (hit) {
        bytes.resize(bytes.size() - source_recipe.size());
        hit = Compatible(input, bytes, kind);
    }
    if (hit) {
        std::array<std::uint8_t, 16> previous;
        std::copy_n(bytes.begin() + 4, previous.size(), previous.begin());
        hit = Sign(utils.Get(), validator.Get(), bytes) && std::equal(previous.begin(), previous.end(), bytes.begin() + 4);
    }
    if (!hit) {
        if (!prepare_if_missing) return {};
        ComPtr<IDxcBlobEncoding> source;
        ComPtr<IDxcOptimizer> optimizer;
        ComPtr<IDxcAssembler> assembler;
        if (FAILED(utils->CreateBlobFromPinned(original.data(), static_cast<UINT>(original.size()), DXC_CP_ACP, &source)) ||
            FAILED(tools.compiler(CLSID_DxcOptimizer, IID_PPV_ARGS(&optimizer))) ||
            FAILED(tools.compiler(CLSID_DxcAssembler, IID_PPV_ARGS(&assembler)))) return {};
        auto options = passes;
        ComPtr<IDxcBlob> bitcode, output;
        ComPtr<IDxcOperationResult> assembled;
        if (FAILED(optimizer->RunOptimizer(source.Get(), options.data(), static_cast<UINT>(options.size()), &bitcode, nullptr)) ||
            !bitcode || FAILED(assembler->AssembleToContainer(bitcode.Get(), &assembled)) || !Succeeded(assembled.Get()) ||
            FAILED(assembled->GetResult(&output)) || !output) return {};
        const auto* p = static_cast<const std::uint8_t*>(output->GetBufferPointer());
        if (!Compatible(input, {p, output->GetBufferSize()}, kind)) return {};
        bytes.assign(p, p + output->GetBufferSize());
        if (!Sign(utils.Get(), validator.Get(), bytes)) return {};
        // Bind the cached payload to its expected input even if a valid cache
        // entry for a different program was renamed or copied over this path.
        const auto size = bytes.size();
        bytes.insert(bytes.end(), source_recipe.begin(), source_recipe.end());
        (void)cache.Store(key, bytes);
        bytes.resize(size);
    }
    auto result = std::make_shared<NativeShaderBinary>();
    result->digest = ComputeSha256(bytes.data(), bytes.size());
    result->bytes = std::move(bytes);
    return result;
} catch (const std::exception&) {
    return {};
}
} // namespace

std::shared_ptr<const NativeShaderBinary> OptimizeNativeCompute(ShaderDiskCache& cache, Bytes original) {
    return NativeVariant(cache, original, ProgramKind::Compute, true);
}

std::shared_ptr<const NativeShaderBinary> PreparedNativePixel(ShaderDiskCache& cache, Bytes original, bool prepare_if_missing) {
    return NativeVariant(cache, original, ProgramKind::Pixel, prepare_if_missing);
}
} // namespace xsx::shader
