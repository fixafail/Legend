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

// Kompiliert HLSL ueber ThreadLocalDxcCompiler (dxcompiler.dll -> DXIL) und signiert ueber dxil.dll.
DxilCompileResult CompileHlslToSignedDxil(const std::string& hlsl_source,
                                          const std::string& entry_point,
                                          ShaderStage stage,
                                          std::uint32_t max_sm_minor = 6u) noexcept;

} // namespace xsx::shader
