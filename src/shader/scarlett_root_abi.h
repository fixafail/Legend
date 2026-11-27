#pragma once

#include <d3d12.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace xsx::shader {

struct PsvResourceBinding;

enum class ScarlettRootDescKind : std::uint8_t {
    RootConstants = 0,
    RootSrv = 1,
    RootUav = 2,
    RootCbv = 3
};

struct ScarlettRootConstantRange {
    std::uint32_t shader_register = 0;
    std::uint32_t register_space = 0;
    std::uint32_t root_param_index = 0;
    std::uint32_t start_sgpr = 0;
    std::uint32_t num_dwords = 0;
};

struct PipelineRootBinding {
    std::uint32_t index;
    ScarlettRootDescKind kind;
    std::uint32_t shader_register;
    std::uint32_t space;
};

struct PipelineRootLayout {
    std::vector<PipelineRootBinding> direct;
    std::uint64_t fingerprint = 0;
    // Guest user-data layout of the root signature: the dword size of every root parameter in
    // order and its directly indexed heap flags. Loose FSPX programs carry no heap-base record;
    // their heap base SGPRs follow the root parameters (ResolveFspxHeapBases).
    std::vector<std::uint16_t> param_dwords;
    bool resource_heap_indexed = false;
    bool sampler_heap_indexed = false;
    void Add(PipelineRootBinding binding);
    void SetUserData(std::vector<std::uint16_t> dwords, bool resource_heap, bool sampler_heap);
};

struct ScarlettRootDescriptor {
    ScarlettRootDescKind kind = ScarlettRootDescKind::RootSrv;
    std::uint32_t shader_register = 0;
    std::uint32_t register_space = 0;
    std::uint32_t root_param_index = 0;
    std::uint32_t start_sgpr = 0; // Belegt 2 SGPRs (64-Bit-GPU-VA)
};

struct ScarlettTableBinding {
    std::uint32_t rsrc_class = 0;         // 0x300=SRV, 0x302=CBV, 0x303=UAV
    std::uint32_t psv_res_type = 0;       // PsvResourceType
    std::uint32_t psv_res_kind = 0;       // DXIL ResourceKind (1=1D, 2=2D, 3=2DMS, 4=3D, 5=Cube, 11=RawBuf, 12=StructBuf...)
    std::uint32_t register_space = 0;
    std::uint32_t shader_register = 0;
    std::uint32_t root_param_index = 0;
    std::uint32_t table_ptr_sgpr = 0;
    std::uint32_t table_dword_offset = 0; // Byte-Offset in Tabelle = table_dword_offset * 4
    std::uint32_t descriptor_dwords = 4;  // 4 (V#/CBV = 16 B) oder 8 (T# = 32 B)
    std::uint32_t stride_or_dim = 0;
};

struct ScarlettStaticSampler {
    std::uint32_t sampler_register = 0;
    std::uint32_t register_space = 0;
    std::uint32_t encoded_flags = 0;
};

struct ScarlettRootTableParam {
    std::uint32_t root_param_index = 0;
    std::uint32_t table_ptr_sgpr = 0;
    bool is_sampler_table = false;
};

struct ScarlettRootAbi {
    bool has_fssm_abi = false;
    bool has_meta_section = false;
    bool is_wave32 = false;               // StageHeader +0x24 Bit 5 (0x20): 1=Wave32, 0=Wave64
    std::uint8_t compute_tgid_mask = 0x7u;
    std::uint8_t compute_user_sgprs = 0u;
    bool has_spilled_user_data = false;
    std::int32_t active_stage_slot = -1;
    std::int32_t compute_gid_sgpr = -1;       // CS StageHeader +0x24 Bits [20:16]: USER_SGPR_COUNT -> SV_GroupID.xyz
    std::int32_t graphics_sys_sgpr = -1;      // System-SGPR-Hinweis fuer VS/PS
    std::int32_t bindless_res_heap_sgpr = -1; // META kind=5: CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED Basis-SGPR
    std::int32_t bindless_samp_heap_sgpr = -1;// META kind=6: SAMPLER_HEAP_DIRECTLY_INDEXED Basis-SGPR
    bool uses_resource_heap = false;          // FSPX 0x42 form 2: resource/UAV through the descriptor heap
    bool uses_sampler_heap = false;           // FSPX 0x42 form 2: sampler through the sampler heap
    std::uint32_t max_abi_sgpr_used = 0;
    std::uint32_t lds_byte_size = 0;      // StageHeader +0x5C: exakte LDS-Groesse in Bytes
    std::uint32_t compute_pgm_rsrc2 = 0;  // Compute: raw COMPUTE_PGM_RSRC2 (FSSM StageHeader +0x88, FSPX section 0)
    std::uint32_t spi_ps_input_ena = 0;   // PS StageHeader +0x194: SPI_PS_INPUT_ENA
    std::uint32_t spi_ps_input_addr = 0;  // PS StageHeader +0x198: SPI_PS_INPUT_ADDR (Baryzentrik & POS_X..W VGPRs)
    std::vector<std::uint8_t> ps_attr_to_isg_reg; // PS StageHeader +0x88: attr0..31 -> ISG1 register_index
    bool has_ps_attribute_table = false; // Includes a validated table with zero physical attributes.
    std::vector<std::uint8_t> export_to_osg_reg;  // VS/MS PARAM slot -> logical output row
    std::uint32_t packed_varying_reg_mask = 0;   // physical 4 x (two FP16 values) in a signature row
    std::string debug_entry_name;

    std::vector<ScarlettRootConstantRange> root_constants;
    std::vector<ScarlettRootDescriptor> root_descriptors;
    std::vector<ScarlettTableBinding> table_bindings;
    std::vector<ScarlettRootTableParam> root_tables;
    std::vector<ScarlettStaticSampler> static_samplers;

    const ScarlettTableBinding* FindTableBinding(std::uint32_t table_sgpr,
                                                 std::uint32_t dword_offset) const noexcept;
    const ScarlettRootDescriptor* FindRootDescriptorBySgpr(std::uint32_t start_sgpr) const noexcept;
    const ScarlettRootTableParam* FindRootTableBySgpr(std::uint32_t table_sgpr) const noexcept;
    const ScarlettRootConstantRange* FindRootConstantByReg(std::uint32_t space,
                                                           std::uint32_t shader_reg) const noexcept;
};

// Parst ein entpacktes Xbox-Series-X-FSSM-Modul exakt anhand seines StageHeaders (+0x18..+0x70),
// extrahiert den reinen gfx10-Befehlsstrom (ohne FSSM-Header/PS-Epiloge) sowie META/RSRC-Tabellen.
bool ParseFssmModule(const std::uint8_t* fssm_bytes,
                     std::size_t fssm_size,
                     const std::vector<PsvResourceBinding>& psv_resources,
                     ScarlettRootAbi& out_abi,
                     std::vector<std::uint32_t>& out_isa_words,
                     std::uint32_t user_sgpr_base = 0) noexcept;

bool ParseFspxSection7Abi(const std::uint8_t* sec7_bytes,
                          std::size_t sec7_size,
                          std::uint32_t compute_pgm_rsrc2,
                          bool is_wave32,
                          std::uint32_t lds_byte_size,
                          const std::vector<PsvResourceBinding>& psv_resources,
                          ScarlettRootAbi& out_abi) noexcept;

// True when a loose FSPX section 7 holds an intact record stream (0x403 header, matching
// length, 0x41* 0x42* records and one trailing 0x43 footer). Only then is its root map complete.
bool IsCompleteFspxSection7RecordStream(const std::uint8_t* sec7_bytes, std::size_t sec7_size) noexcept;

// Applies the root signature's user-data layout to a loose FSPX program: the user SGPRs hold the
// root parameters in order (descriptor table 1 dword, root descriptor 2, root constants
// Num32BitValues), then the resource heap base when CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED is set and the
// sampler heap base when SAMPLER_HEAP_DIRECTLY_INDEXED is set. Applies nothing unless every record
// agrees with that layout and its end equals the program's USER_SGPR count. Root constants are
// limited to Num32BitValues; the heap bases are set only for heaps the program indexes.
bool ResolveFspxHeapBases(ScarlettRootAbi& abi, const PipelineRootLayout& layout) noexcept;

// ---------------------------------------------------------------------------
// AMD gfx10 (RDNA-2 / Xbox Series X) Hardware-Deskriptor-Decoder (V#, T#, S#)
// ---------------------------------------------------------------------------
struct DecodedGfx10BufferDesc {
    std::uint64_t gpu_va = 0;
    std::uint32_t stride = 0;
    std::uint32_t num_records = 0;
    std::uint64_t byte_size = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT shader_4_component_mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    bool is_raw = false;
    bool is_structured = false;
    bool is_typed = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
};

struct DecodedGfx10ImageDesc {
    std::uint64_t gpu_va = 0;         // Bereinigte Basisadresse (= image_base_va, ohne pipe_bank_xor)
    std::uint64_t raw_va = 0;         // Ungefilterte 40-Bit-256B-Adresse aus W0/W1
    std::uint64_t image_base_va = 0;  // 64KB/4KB/256B-bereinigte Basisadresse
    std::uint32_t width = 1;
    std::uint32_t height = 1;
    std::uint32_t depth_or_array = 1;
    std::uint32_t base_level = 0;
    std::uint32_t mip_levels = 1;
    std::uint32_t first_array_slice = 0;
    std::uint32_t array_size = 1;
    std::uint32_t sample_count = 1;
    std::uint32_t swizzle_mode = 0;
    std::uint8_t pipe_bank_xor = 0;
    std::uint8_t max_mip = 0;
    std::uint8_t total_resource_mips = 1;
    bool compression_en = false;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_RESOURCE_DIMENSION resource_dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    UINT shader_4_component_mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav_desc{};
};

struct DecodedGfx10SamplerDesc {
    D3D12_SAMPLER_DESC sampler_desc{};
    bool force_unnormalized = false;
};

bool DecodeGfx10VSharp(const std::uint32_t words[4], DecodedGfx10BufferDesc& out) noexcept;
bool DecodeGfx10TSharp(const std::uint32_t words[8], DecodedGfx10ImageDesc& out) noexcept;
bool DecodeGfx10SSharp(const std::uint32_t words[4], DecodedGfx10SamplerDesc& out) noexcept;

void EncodeGfx10VSharp(std::uint64_t gpu_va,
                       std::uint32_t stride,
                       std::uint32_t num_records,
                       DXGI_FORMAT typed_format,
                       bool is_raw,
                       std::uint32_t out_words[4]) noexcept;

void EncodeGfx10TSharp2D(std::uint64_t gpu_va,
                         std::uint32_t width,
                         std::uint32_t height,
                         std::uint32_t array_slices,
                         std::uint32_t base_mip,
                         std::uint32_t mip_levels,
                         DXGI_FORMAT format,
                         std::uint32_t swizzle_mode,
                         bool is_cube,
                         std::uint32_t out_words[8],
                         std::uint8_t pipe_bank_xor = 0u,
                         std::uint32_t total_resource_mips = 0u) noexcept;

void EncodeGfx10SSharp(const D3D12_SAMPLER_DESC& desc, std::uint32_t out_words[4]) noexcept;

} // namespace xsx::shader
