#pragma once

#include "shader/scarlett_root_abi.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xsx::shader {

enum class ShaderStage : std::uint8_t {
    Pixel = 0,
    Vertex = 1,
    Geometry = 2,
    Hull = 3,
    Domain = 4,
    Compute = 5,
    Mesh = 6,
    Amplification = 7,
    Unknown = 255
};

enum class ContainerKind : std::uint8_t {
    Unknown = 0,
    NativeDesktopDxil = 1,
    ScarlettXdatFssm = 2,
    ScarlettAcccFspx = 3,
    RawRdna2Isa = 4,
    OpaqueSignatureOnly = 5
};

struct SignatureElement {
    std::string semantic_name;
    std::uint32_t semantic_index = 0;
    std::uint32_t system_value = 0;   // D3D_NAME
    std::uint32_t component_type = 3; // 1=UINT, 2=SINT, 3=FLOAT
    std::uint32_t register_index = 0;
    std::uint8_t mask = 0x0F;
    std::uint8_t rw_mask = 0x0F;
    std::uint8_t interp_mode = 0;     // DXIL InterpolationMode (1=Constant, 2=Linear, 3=LinearCentroid, 4=Nopersp...)
    std::uint32_t stream = 0;
    bool packed_half_varying = false;
    // Packed halves use a flat, bit-preserving float channel. An inactive
    // consumer row can have the same FLOAT16 semantic without a physical attribute record.
    std::uint32_t NativeType() const noexcept { return packed_half_varying ? 3u : component_type; }
    std::uint8_t NativeMask() const noexcept { return packed_half_varying ? 0xFu : mask; }
};

enum class PsvResourceType : std::uint32_t {
    Invalid = 0,
    Sampler = 1,
    Cbv = 2,
    SrvTyped = 3,
    SrvRaw = 4,
    SrvStructured = 5,
    UavTyped = 6,
    UavRaw = 7,
    UavStructured = 8,
    UavStructuredWithCounter = 9,
    NumTypes = 10
};

struct PsvResourceBinding {
    std::uint32_t res_type = 0;
    std::uint32_t space = 0;
    std::uint32_t lower_bound = 0;
    std::uint32_t upper_bound = 0;
    std::uint32_t res_kind = 0;
    std::uint32_t res_flags = 0;
};

struct ParsedShaderContainer {
    ContainerKind kind = ContainerKind::Unknown;
    ShaderStage stage = ShaderStage::Unknown;
    bool has_dxbc_header = false;
    bool has_rts0 = false;
    bool is_wave32 = false;                      // True bei FSSM StageHeader +0x24 Bit 5 (Wave32 CS)
    std::uint32_t num_threads[3] = {1u, 1u, 1u};
    std::uint16_t mesh_max_vertices = 0;
    std::uint16_t mesh_max_primitives = 0;
    std::uint8_t mesh_topology = 0;
    std::uint32_t mesh_payload_bytes = 0;
    std::vector<SignatureElement> inputs;
    std::vector<SignatureElement> outputs;
    std::vector<PsvResourceBinding> resources;
    std::vector<std::uint8_t> rts0_bytes;
    std::vector<std::uint8_t> native_dxbc_bytes; // Gefuellt bei NativeDesktopDxil
    std::vector<std::uint8_t> unpacked_module;   // FSSM oder FSPX Rohdaten (Diagnose)
    std::vector<std::uint32_t> rdna2_words;      // Extrahierte RDNA-2 ISA Dwords (ohne Praeambel)
    ScarlettRootAbi root_abi{};                  // Exaktes Xbox-Series-X SGPR-/Root-ABI (bei FSSM)
    std::string diagnostic;
};

// Parst einen Shader-Blob (DXBC/DXIL, DXBC/XDAT/XBCH/FSSM, DXBC/ACCC/FSPX oder rohe RDNA-2-ISA).
bool ParseShaderContainer(const void* data,
                          std::size_t size,
                          ShaderStage expected_stage,
                          ParsedShaderContainer& out) noexcept;

const char* ShaderStageName(ShaderStage stage) noexcept;
const char* ContainerKindName(ContainerKind kind) noexcept;
bool DxilLimitsResourcesToRootTables(const std::vector<std::uint8_t>& bytecode) noexcept;

} // namespace xsx::shader
