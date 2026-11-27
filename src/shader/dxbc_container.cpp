#include "shader/dxbc_container.h"
#include "shims/xcrdapi/decompression.h"
#include <d3d12shader.h>

#include <algorithm>
#include <cstring>

namespace xsx::shader {

namespace {

std::uint16_t ReadU16(const std::uint8_t* p) noexcept {
    std::uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint32_t ReadU32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

std::uint64_t ReadU64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

bool HasFourCC(const std::uint8_t* p, const char (&fcc)[5]) noexcept {
    return std::memcmp(p, fcc, 4) == 0;
}

std::string ReadCStringBounded(const std::uint8_t* base, std::size_t len, std::size_t offset) noexcept {
    if (!base || offset >= len) return {};
    std::size_t end = offset;
    const std::size_t limit = (std::min<std::size_t>)(len, offset + 128u);
    while (end < limit && base[end] != 0) ++end;
    return std::string(reinterpret_cast<const char*>(base + offset), end - offset);
}

void ParseSignatureChunk(const std::uint8_t* chunk,
                         std::size_t chunk_size,
                         bool has_stream_word,
                         std::vector<SignatureElement>& out) noexcept {
    out.clear();
    if (!chunk || chunk_size < 8u) return;
    const std::uint32_t count = ReadU32(chunk);
    const std::uint32_t elem_size = has_stream_word ? 32u : 24u;
    const std::size_t table_start = 8u;
    if (count > 256u || table_start + static_cast<std::size_t>(count) * elem_size > chunk_size) {
        return;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* e = chunk + table_start + static_cast<std::size_t>(i) * elem_size;
        SignatureElement el{};
        std::size_t off = 0;
        if (has_stream_word) {
            el.stream = ReadU32(e);
            off = 4u;
        }
        const std::uint32_t name_off = ReadU32(e + off);
        el.semantic_name = ReadCStringBounded(chunk, chunk_size, name_off);
        el.semantic_index = ReadU32(e + off + 4u);
        el.system_value = ReadU32(e + off + 8u);
        el.component_type = ReadU32(e + off + 12u);
        el.register_index = ReadU32(e + off + 16u);
        el.mask = e[off + 20u];
        el.rw_mask = e[off + 21u];
        if (el.semantic_name.empty()) {
            el.semantic_name = "TEXCOORD";
        }
        out.push_back(std::move(el));
    }
}

void ParsePsv0Chunk(const std::uint8_t* chunk, std::size_t chunk_size, ParsedShaderContainer& out) noexcept {
    if (!chunk || chunk_size < 4u) return;
    const std::uint32_t info_size = ReadU32(chunk);
    if (info_size < 0x20u || info_size > chunk_size - 4u) return;

    const std::uint8_t* info = chunk + 4u;
    // PSVRuntimeInfo0: +0x18 (offset 24 im Info-Block): ShaderStage (u8), UsesViewID (u8), ...
    if (info_size >= 28u) {
        const std::uint8_t stage_val = info[24];
        // D3D12_SHVER_TYPE: 0=PS, 1=VS, 2=GS, 3=HS, 4=DS, 5=CS, 13=MS, 14=AS
        if (stage_val <= static_cast<std::uint8_t>(ShaderStage::Compute)) {
            out.stage = static_cast<ShaderStage>(stage_val);
        } else if (stage_val == 13u) {
            out.stage = ShaderStage::Mesh;
        } else if (stage_val == 14u) {
            out.stage = ShaderStage::Amplification;
        }
    }
    if (out.stage == ShaderStage::Mesh) {
        out.mesh_payload_bytes = ReadU32(info + 8);
        out.mesh_max_vertices = ReadU16(info + 12);
        out.mesh_max_primitives = ReadU16(info + 14);
        out.mesh_topology = info[27];
    }
    if ((out.stage == ShaderStage::Compute || out.stage == ShaderStage::Mesh ||
         out.stage == ShaderStage::Amplification) && info_size >= 0x30u) {
        // NumThreadsX/Y/Z follow the 36-byte PSVRuntimeInfo1 in PSVRuntimeInfo2.
        const std::uint32_t tx = ReadU32(info + 0x24u);
        const std::uint32_t ty = ReadU32(info + 0x28u);
        const std::uint32_t tz = ReadU32(info + 0x2Cu);
        if (tx >= 1u && tx <= 1024u) out.num_threads[0] = tx;
        if (ty >= 1u && ty <= 1024u) out.num_threads[1] = ty;
        if (tz >= 1u && tz <= 64u) out.num_threads[2] = tz;
    }

    const std::size_t after_info = 4u + info_size;
    if (after_info + 4u > chunk_size) return;
    const std::uint32_t res_count = ReadU32(chunk + after_info);
    std::size_t pos = after_info + 4u;
    if (res_count > 0u) {
        if (res_count > 1024u || pos + 4u > chunk_size) return;
        const std::uint32_t res_stride = ReadU32(chunk + pos);
        pos += 4u;
        if ((res_stride != 24u && res_stride != 16u) ||
            pos + static_cast<std::size_t>(res_count) * res_stride > chunk_size) {
            return;
        }
        out.resources.clear();
        for (std::uint32_t i = 0; i < res_count; ++i) {
            const std::uint8_t* r = chunk + pos + static_cast<std::size_t>(i) * res_stride;
            PsvResourceBinding b{};
            b.res_type = ReadU32(r + 0u);
            b.space = ReadU32(r + 4u);
            b.lower_bound = ReadU32(r + 8u);
            b.upper_bound = ReadU32(r + 12u);
            if (res_stride >= 24u) {
                b.res_kind = ReadU32(r + 16u);
                b.res_flags = ReadU32(r + 20u);
            }
            out.resources.push_back(b);
        }
        pos += static_cast<std::size_t>(res_count) * res_stride;
    }

    // PSVSignatureElement0-Tabelle parsen (liefert InterpolationMode fuer PS-Inputs bei Byte +13)
    if (info_size >= 0x20u && pos + 8u <= chunk_size) {
        const std::uint8_t sig_in_cnt = info[0x1Cu];
        const std::uint8_t sig_out_cnt = info[0x1Du];
        const std::uint32_t str_sz = ReadU32(chunk + pos);
        pos += 4u + ((static_cast<std::size_t>(str_sz) + 3u) & ~std::size_t(3u));
        if (pos + 4u <= chunk_size) {
            const std::uint32_t sem_idx_cnt = ReadU32(chunk + pos);
            pos += 4u + static_cast<std::size_t>(sem_idx_cnt) * 4u;
            if ((sig_in_cnt > 0u || sig_out_cnt > 0u) && pos + 4u <= chunk_size) {
                const std::uint32_t sig_elem_sz = ReadU32(chunk + pos);
                pos += 4u;
                if (sig_elem_sz >= 16u &&
                    pos + static_cast<std::size_t>(sig_in_cnt) * sig_elem_sz <= chunk_size) {
                    const std::size_t n_match = (std::min<std::size_t>)(sig_in_cnt, out.inputs.size());
                    for (std::size_t i = 0u; i < n_match; ++i) {
                        const std::uint8_t* se = chunk + pos + i * sig_elem_sz;
                        out.inputs[i].interp_mode = se[13u];
                    }
                    const std::size_t out_base = pos + static_cast<std::size_t>(sig_in_cnt) * sig_elem_sz;
                    if (sig_out_cnt > 0u &&
                        out_base + static_cast<std::size_t>(sig_out_cnt) * sig_elem_sz <= chunk_size) {
                        const std::size_t n_out = (std::min<std::size_t>)(sig_out_cnt, out.outputs.size());
                        for (std::size_t j = 0u; j < n_out; ++j) {
                            const std::uint8_t* se_out = chunk + out_base + j * sig_elem_sz;
                            out.outputs[j].interp_mode = se_out[13u];
                        }
                    }
                }
            }
        }
    }
}

// Sucht in einer Scarlett Shader-Code-Sektion nach der 6-Dword-RDNA2-Praeambel (0xD580 / 0x03FF / 0x03FE)
// und liest bis zu s_endpgm (0xBF810000).
bool ExtractRdna2WordsFromCodeBlock(const std::uint8_t* code,
                                    std::size_t code_size,
                                    std::vector<std::uint32_t>& words_out) noexcept {
    words_out.clear();
    if (!code || code_size < 4u) return false;

    const std::size_t dword_count = code_size / 4u;
    std::size_t start_dword = 0u;
    bool found_preamble = false;

    // Empirisch in FSSM & FSPX belegte 3-Dword-Hash-Tripel vor dem ersten Befehl:
    // w[0] = 0xD580xxxx, w[1] = 0x03FExxxx oder 0x03FFxxxx ((w1 >> 17) == 0x01FF), w[2] = 32-Bit-Hash.
    for (std::size_t i = 0; i + 6u <= dword_count; ++i) {
        const std::uint32_t w0 = ReadU32(code + i * 4u);
        const std::uint32_t w1 = ReadU32(code + (i + 1u) * 4u);
        const std::uint32_t w3 = ReadU32(code + (i + 3u) * 4u);
        const std::uint32_t w4 = ReadU32(code + (i + 4u) * 4u);
        if ((w0 >> 16) == 0xD580u && (w1 >> 17) == 0x01FFu &&
            (w3 >> 16) == 0xD580u && (w4 >> 17) == 0x01FFu) {
            start_dword = i + 6u;
            while (start_dword + 3u <= dword_count) {
                const std::uint32_t wn0 = ReadU32(code + start_dword * 4u);
                const std::uint32_t wn1 = ReadU32(code + (start_dword + 1u) * 4u);
                if ((wn0 >> 16) == 0xD580u && (wn1 >> 17) == 0x01FFu) {
                    start_dword += 3u;
                } else {
                    break;
                }
            }
            found_preamble = true;
            break;
        }
    }

    if (!found_preamble) {
        // Fallback: nach s_endpgm (0xBF810000) suchen; falls vorhanden, ab Offset 0 oder erstem gueltigen SOPP
        bool has_endpgm = false;
        for (std::size_t i = 0; i < dword_count; ++i) {
            if (ReadU32(code + i * 4u) == 0xBF810000u) {
                has_endpgm = true;
                break;
            }
        }
        if (!has_endpgm) return false;
    }

    for (std::size_t i = start_dword; i < dword_count; ++i) {
        const std::uint32_t w = ReadU32(code + i * 4u);
        if (w == 0xBF9F0000u) break; // s_code_end padding
        if (i > start_dword && (w >> 16) == 0xD580u) break;
        words_out.push_back(w);
    }
    return !words_out.empty();
}

bool TryUnpackXdat(const std::uint8_t* xdat,
                   std::size_t xdat_size,
                   const std::uint8_t* chunk_base,
                   std::size_t chunk_size,
                   ParsedShaderContainer& out) noexcept {
    if (!xdat || xdat_size < 12u || !HasFourCC(xdat, "XDAT")) return false;
    const std::uint32_t entry_count = ReadU32(xdat + 4u);
    if (entry_count > 64u || 12u + static_cast<std::size_t>(entry_count) * 12u > xdat_size) return false;

    for (std::uint32_t i = 0; i < entry_count; ++i) {
        const std::uint8_t* ent = xdat + 12u + static_cast<std::size_t>(i) * 12u;
        const std::uint32_t type = ReadU32(ent + 0u);
        const std::uint32_t off = ReadU32(ent + 4u);
        const std::uint32_t sz = ReadU32(ent + 8u);

        // XDAT-Offsets in DXIL-Chunks beziehen sich auf chunk_base (DXIL-Header +0x00),
        // bei alleinstehendem XDAT auf xdat selbst.
        const std::uint8_t* xbch = nullptr;
        if (chunk_base && static_cast<std::size_t>(off) + sz <= chunk_size && sz >= 24u &&
            HasFourCC(chunk_base + off, "XBCH")) {
            xbch = chunk_base + off;
        } else if (static_cast<std::size_t>(off) + sz <= xdat_size && sz >= 24u &&
                   HasFourCC(xdat + off, "XBCH")) {
            xbch = xdat + off;
        }
        if (!xbch || (type != 0x0Du && !HasFourCC(xbch, "XBCH"))) continue;

        const std::uint64_t comp_sz = ReadU64(xbch + 8u);
        const std::uint64_t uncomp_sz = ReadU64(xbch + 16u);
        if (24u + comp_sz > sz || uncomp_sz == 0ULL || uncomp_sz > 16ULL * 1024ULL * 1024ULL) continue;

        out.unpacked_module.assign(static_cast<std::size_t>(uncomp_sz), 0u);
        std::size_t written = 0u;
        const HRESULT hr = xsx::ds::DecompressZlibRfc1950(
            xbch + 24u, static_cast<std::size_t>(comp_sz),
            out.unpacked_module.data(), out.unpacked_module.size(), &written);
        if (SUCCEEDED(hr) && written > 0u) {
            out.unpacked_module.resize(written);
            if (!ParseFssmModule(out.unpacked_module.data(), out.unpacked_module.size(),
                                 out.resources, out.root_abi, out.rdna2_words,
                                 out.stage == ShaderStage::Mesh ? 8u : 0u)) {
                (void)ExtractRdna2WordsFromCodeBlock(
                    out.unpacked_module.data(), out.unpacked_module.size(), out.rdna2_words);
            }
            out.is_wave32 = out.root_abi.is_wave32;
            if (out.root_abi.packed_varying_reg_mask) {
                auto& varyings = out.stage == ShaderStage::Pixel ? out.inputs : out.outputs;
                const auto& physical = out.stage == ShaderStage::Pixel ? out.root_abi.ps_attr_to_isg_reg
                                                                      : out.root_abi.export_to_osg_reg;
                // A packed parameter carries two logical half values in each
                // DWORD. Only rows wired to a hardware attribute or export
                // occupy native interface space. A permutation can retain an
                // unused logical half row in ISG1/OSG1 with a different mask.
                if (!physical.empty()) {
                    std::erase_if(varyings, [&physical](const SignatureElement& el) {
                        return el.system_value == 0 && el.component_type == 6 &&
                            std::find(physical.begin(), physical.end(), el.register_index) == physical.end();
                    });
                }
                for (auto& el : varyings) {
                    el.packed_half_varying = el.register_index < 32u && el.system_value == 0u &&
                        (out.root_abi.packed_varying_reg_mask & (1u << el.register_index)) != 0;
                }
            }
            return true;
        }
    }
    return false;
}

bool TryUnpackFspx(const std::uint8_t* fspx, std::size_t fspx_size, ParsedShaderContainer& out) noexcept {
    if (!fspx || fspx_size < 16u || !HasFourCC(fspx, "FSPX")) return false;
    const std::uint32_t entry_count = ReadU32(fspx + 8u);
    if (entry_count > 64u || 16u + static_cast<std::size_t>(entry_count) * 16u > fspx_size) return false;

    out.unpacked_module.assign(fspx, fspx + fspx_size);
    bool extracted_code = false;
    std::uint32_t rsrc2 = 0u;
    const std::uint8_t* sec7_ptr = nullptr;
    std::size_t sec7_sz = 0u;
    for (std::uint32_t i = 0; i < entry_count; ++i) {
        const std::uint8_t* ent = fspx + 16u + static_cast<std::size_t>(i) * 16u;
        const std::uint32_t type = ReadU32(ent + 0u);
        const std::uint32_t off = ReadU32(ent + 4u);
        const std::uint32_t sz = ReadU32(ent + 8u);
        if (static_cast<std::size_t>(off) + sz > fspx_size) continue;
        // Sektion type == 0 (28 B) traegt COMPUTE_PGM_RSRC2/3:
        // dwords[4] Bit 20 (0x00100000) = WAVE32_EN; dwords[6] Bits [23:15] = LDS_SIZE in 128-dword (512-byte) blocks for
        // both wave sizes: all 497 FSSM compute programs that also carry exact LDS bytes match this granularity.
        if (type == 0u && sz >= 28u) {
            const std::uint32_t rsrc3 = ReadU32(fspx + off + 16u);
            rsrc2 = ReadU32(fspx + off + 24u);
            const bool w32 = (rsrc3 & 0x00100000u) != 0u;
            const std::uint32_t lds_blocks = (rsrc2 >> 15) & 0x1FFu;
            out.is_wave32 = w32;
            out.root_abi.is_wave32 = w32;
            out.root_abi.lds_byte_size = lds_blocks * 512u;
        } else if (type == 7u && sz >= 24u) {
            sec7_ptr = fspx + off;
            sec7_sz = sz;
        }
        // Sektion type == 6 traegt Praeambel + RDNA-2 ISA
        if (type == 6u && !extracted_code) {
            extracted_code = ExtractRdna2WordsFromCodeBlock(fspx + off, sz, out.rdna2_words);
        }
    }
    if (sec7_ptr) {
        (void)ParseFspxSection7Abi(sec7_ptr, sec7_sz, rsrc2, out.is_wave32,
                                   out.root_abi.lds_byte_size, out.resources, out.root_abi);
    }
    if (extracted_code) return true;
    return ExtractRdna2WordsFromCodeBlock(fspx, fspx_size, out.rdna2_words);
}

} // namespace

bool ParseShaderContainer(const void* data,
                          std::size_t size,
                          ShaderStage expected_stage,
                          ParsedShaderContainer& out) noexcept {
    out = ParsedShaderContainer{};
    out.stage = expected_stage;
    if (!data || size < 4u) {
        out.diagnostic = "Leerer Shader-Blob";
        return false;
    }

    const auto* bytes = static_cast<const std::uint8_t*>(data);

    // 1. Standard-DXBC-Container
    if (size >= 36u && HasFourCC(bytes, "DXBC")) {
        out.has_dxbc_header = true;
        const std::uint32_t total_sz = ReadU32(bytes + 24u);
        const std::uint32_t chunk_cnt = ReadU32(bytes + 28u);
        if (chunk_cnt > 0u && chunk_cnt <= 64u &&
            total_sz <= size &&
            32u + static_cast<std::size_t>(chunk_cnt) * 4u <= size) {
            const std::uint8_t* dxil_chunk = nullptr;
            std::size_t dxil_size = 0;
            const std::uint8_t* accc_chunk = nullptr;
            std::size_t accc_size = 0;

            for (std::uint32_t c = 0; c < chunk_cnt; ++c) {
                const std::uint32_t off = ReadU32(bytes + 32u + static_cast<std::size_t>(c) * 4u);
                if (static_cast<std::size_t>(off) + 8u > size) continue;
                const std::uint8_t* ch_hdr = bytes + off;
                const std::uint32_t ch_sz = ReadU32(ch_hdr + 4u);
                if (static_cast<std::size_t>(off) + 8u + ch_sz > size) continue;
                const std::uint8_t* ch_body = ch_hdr + 8u;

                if (HasFourCC(ch_hdr, "ISG1")) {
                    ParseSignatureChunk(ch_body, ch_sz, true, out.inputs);
                } else if (HasFourCC(ch_hdr, "ISGN") && out.inputs.empty()) {
                    ParseSignatureChunk(ch_body, ch_sz, false, out.inputs);
                } else if (HasFourCC(ch_hdr, "OSG1")) {
                    ParseSignatureChunk(ch_body, ch_sz, true, out.outputs);
                } else if (HasFourCC(ch_hdr, "OSGN") && out.outputs.empty()) {
                    ParseSignatureChunk(ch_body, ch_sz, false, out.outputs);
                } else if (HasFourCC(ch_hdr, "PSV0")) {
                    ParsePsv0Chunk(ch_body, ch_sz, out);
                } else if (HasFourCC(ch_hdr, "RTS0")) {
                    out.has_rts0 = true;
                    out.rts0_bytes.assign(ch_body, ch_body + ch_sz);
                } else if (HasFourCC(ch_hdr, "DXIL")) {
                    dxil_chunk = ch_body;
                    dxil_size = ch_sz;
                } else if (HasFourCC(ch_hdr, "ACCC")) {
                    accc_chunk = ch_body;
                    accc_size = ch_sz;
                }
            }

            if (dxil_chunk && dxil_size >= 28u && HasFourCC(dxil_chunk + 8u, "DXIL")) {
                // DxilBitcodeHeader starts at +8. The offset is relative to the magic,
                // followed by the byte length. Scarlett places its XDAT record at +24.
                const std::uint32_t bc_off = ReadU32(dxil_chunk + 16u);
                const std::uint32_t bc_len = ReadU32(dxil_chunk + 20u);
                const bool bc_in_range = (bc_off >= 16u && bc_off <= dxil_size - 8u && bc_len >= 4u && bc_len <= dxil_size - 8u - bc_off);
                const std::uint8_t* bc = bc_in_range ? (dxil_chunk + 8u + bc_off) : nullptr;
                // Scarlett shaders often carry an XDAT record at +0x18 alongside unstripped DXIL bitcode (BC\xc0\xde);
                // unpack XDAT/FSSM first before falling back to native desktop DXIL passthrough.
                if (bc && HasFourCC(bc, "XDAT") && TryUnpackXdat(bc, bc_len, dxil_chunk, dxil_size, out)) {
                    out.kind = ContainerKind::ScarlettXdatFssm;
                    out.diagnostic = "Scarlett DXIL/XDAT -> XBCH(Zlib) -> FSSM entpackt";
                    return true;
                }
                if (dxil_size >= 28u && HasFourCC(dxil_chunk + 0x18u, "XDAT") &&
                    TryUnpackXdat(dxil_chunk + 0x18u, dxil_size - 0x18u, dxil_chunk, dxil_size, out)) {
                    out.kind = ContainerKind::ScarlettXdatFssm;
                    out.diagnostic = "Scarlett DXIL/XDAT(+0x18) -> XBCH(Zlib) -> FSSM entpackt";
                    return true;
                }
                if (bc && bc[0] == 0x42u && bc[1] == 0x43u && bc[2] == 0xC0u && bc[3] == 0xDEu) {
                    out.kind = ContainerKind::NativeDesktopDxil;
                    out.native_dxbc_bytes.assign(bytes, bytes + size);
                    out.diagnostic = "Natives Desktop-DXIL (BC\\xc0\\xde) Pass-Through";
                    return true;
                }
            }

            if (accc_chunk && accc_size >= 16u && HasFourCC(accc_chunk, "FSPX")) {
                if (TryUnpackFspx(accc_chunk, accc_size, out)) {
                    out.kind = ContainerKind::ScarlettAcccFspx;
                    out.diagnostic = "Scarlett ACCC/FSPX Sektion 6 extrahiert";
                    return true;
                }
            }

            // DXBC mit gueltigen Signaturen/PSV0, aber unbekanntem oder stripped Code-Chunk -> signaturtreue Synthese
            out.kind = ContainerKind::OpaqueSignatureOnly;
            out.diagnostic = "DXBC ohne dekodierbares XDAT/FSPX/DXIL -> signaturtreuer Fallback";
            return true;
        }
    }

    // 2. Direkter FSPX oder XDAT ohne aeusseren DXBC-Wrapper
    if (HasFourCC(bytes, "FSPX") && TryUnpackFspx(bytes, size, out)) {
        out.kind = ContainerKind::ScarlettAcccFspx;
        out.diagnostic = "Direkter FSPX-Container";
        return true;
    }
    if (HasFourCC(bytes, "XDAT") && TryUnpackXdat(bytes, size, bytes, size, out)) {
        out.kind = ContainerKind::ScarlettXdatFssm;
        out.diagnostic = "Direkter XDAT-Container";
        return true;
    }

    // 3. Roher RDNA-2 ISA-Befehlsstrom (4-Byte-ausgerichtet, inkl. 0xBF810000 s_endpgm oder RDNA2-Opcodes)
    if ((size % 4u) == 0u && size >= 4u) {
        const std::size_t n = size / 4u;
        out.rdna2_words.resize(n);
        for (std::size_t i = 0; i < n; ++i) {
            out.rdna2_words[i] = ReadU32(bytes + i * 4u);
        }
        out.kind = ContainerKind::RawRdna2Isa;
        out.diagnostic = "Roher RDNA-2 ISA-Befehlsstrom";
        return true;
    }

    out.diagnostic = "Unbekanntes Shader-Format";
    return false;
}

bool DxilLimitsResourcesToRootTables(const std::vector<std::uint8_t>& bytecode) noexcept {
    const auto* data = bytecode.data();
    if (bytecode.size() < 36 || !HasFourCC(data, "DXBC")) return false;
    const auto size = ReadU32(data + 24);
    const auto count = ReadU32(data + 28);
    if (size > bytecode.size() || size < 36 || count > (size - 32u) / 4u) return false;
    for (std::size_t i = 0; i < count; ++i) {
        const auto offset = ReadU32(data + 32 + 4 * i);
        if (offset > size - 8u) return false;
        if (!HasFourCC(data + offset, "SFI0")) continue;
        const auto length = ReadU32(data + offset + 4);
        if (length < 8 || length > size - offset - 8u) return false;
        return !(ReadU64(data + offset + 8) & D3D_SHADER_REQUIRES_RESOURCE_DESCRIPTOR_HEAP_INDEXING);
    }
    return false;
}

const char* ShaderStageName(ShaderStage stage) noexcept {
    switch (stage) {
        case ShaderStage::Pixel: return "ps";
        case ShaderStage::Vertex: return "vs";
        case ShaderStage::Geometry: return "gs";
        case ShaderStage::Hull: return "hs";
        case ShaderStage::Domain: return "ds";
        case ShaderStage::Compute: return "cs";
        case ShaderStage::Mesh: return "ms";
        case ShaderStage::Amplification: return "as";
        default: return "unknown";
    }
}

const char* ContainerKindName(ContainerKind kind) noexcept {
    switch (kind) {
        case ContainerKind::NativeDesktopDxil: return "NativeDesktopDxil";
        case ContainerKind::ScarlettXdatFssm: return "ScarlettXdatFssm";
        case ContainerKind::ScarlettAcccFspx: return "ScarlettAcccFspx";
        case ContainerKind::RawRdna2Isa: return "RawRdna2Isa";
        case ContainerKind::OpaqueSignatureOnly: return "OpaqueSignatureOnly";
        default: return "Unknown";
    }
}

} // namespace xsx::shader
