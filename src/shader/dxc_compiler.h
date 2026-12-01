#pragma once

#include "shader/dxbc_container.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

struct IDxcUtils;
struct IDxcCompiler3;
struct IDxcValidator;

namespace xsx::shader {

struct DxilCompileResult {
    bool success = false;
    bool signed_dxil = false;
    std::vector<std::uint8_t> bytecode;
    std::string target_profile;
    std::string errors;
};

// Persistente pro-Thread-DXC-Instanzhaltung (vermeidet DxcCreateInstance/Release pro Shader).
class ThreadLocalDxcCompiler {
public:
    static ThreadLocalDxcCompiler& GetForCurrentThread() noexcept;

    DxilCompileResult Compile(std::string_view hlsl_source,
                              std::string_view entry_point,
                              ShaderStage stage,
                              std::uint32_t max_sm_minor = 6u) noexcept;

    bool IsReady() const noexcept { return utils_ != nullptr && compiler_ != nullptr; }

    static std::uint64_t GetCompilerInstancesCreated() noexcept;

    ThreadLocalDxcCompiler(const ThreadLocalDxcCompiler&) = delete;
    ThreadLocalDxcCompiler& operator=(const ThreadLocalDxcCompiler&) = delete;

private:
    ThreadLocalDxcCompiler() noexcept;
    ~ThreadLocalDxcCompiler() noexcept;

    IDxcUtils* utils_ = nullptr;
    IDxcCompiler3* compiler_ = nullptr;
    IDxcValidator* validator_ = nullptr;
};

// Optimization level passed to DXC for an HLSL text of the given size and stage (PKT-50: compute of 256 KiB to
// 1.25 MiB gets -O1).
const wchar_t* SelectDxcOptimizationFlag(std::size_t hlsl_bytes, ShaderStage stage = ShaderStage::Unknown) noexcept;
// Target profile (for example cs_6_6) for a stage and the highest supported SM 6 minor version.
std::string DxcTargetProfile(ShaderStage stage, std::uint32_t max_sm_minor);
// PKT-33 (RA S-09): SHA-256 of the loaded dxcompiler.dll and dxil.dll. Part of the stage-1 cache key, so DXIL
// cached with another compiler or validator is not used.
const std::string& DxcCompilerIdentity();
// Everything besides the HLSL text that determines the signed DXIL: compiler and validator
// binaries and the exact DXC arguments. Used for the HLSL-keyed DXIL cache.
std::string DescribeDxcInvocation(std::size_t hlsl_bytes, std::string_view entry_point,
                                  ShaderStage stage, std::uint32_t max_sm_minor);

// Kompiliert HLSL ueber ThreadLocalDxcCompiler (dxcompiler.dll -> DXIL) und signiert ueber dxil.dll.
DxilCompileResult CompileHlslToSignedDxil(const std::string& hlsl_source,
                                          const std::string& entry_point,
                                          ShaderStage stage,
                                          std::uint32_t max_sm_minor = 6u) noexcept;

} // namespace xsx::shader
