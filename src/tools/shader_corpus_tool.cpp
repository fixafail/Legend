#include "shader/llvm_isa_diff.h"
#include "shader/shader_corpus.h"
#include "shader/shader_recompiler.h"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    std::vector<std::filesystem::path> corpus_dirs;
    std::vector<std::filesystem::path> pe_files;
    std::filesystem::path cache_dir;
    std::filesystem::path out_report_path;
    std::filesystem::path llvm_mc_path;
    std::string dump_hlsl_target;
    bool enable_recompile = true;
    bool recompile_explicit = false;
    bool strict_mode = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--corpus-dir" && i + 1 < argc) {
            corpus_dirs.emplace_back(argv[++i]);
        } else if (arg == "--scan-pe" && i + 1 < argc) {
            pe_files.emplace_back(argv[++i]);
        } else if (arg == "--cache-dir" && i + 1 < argc) {
            cache_dir = argv[++i];
        } else if (arg == "--out" && i + 1 < argc) {
            out_report_path = argv[++i];
        } else if (arg == "--llvm-diff" && i + 1 < argc) {
            llvm_mc_path = argv[++i];
        } else if (arg == "--dump-hlsl" && i + 1 < argc) {
            dump_hlsl_target = argv[++i];
        } else if (arg == "--no-recompile") {
            enable_recompile = false;
            recompile_explicit = true;
        } else if (arg == "--recompile") {
            enable_recompile = true;
            recompile_explicit = true;
        } else if (arg == "--strict") {
            strict_mode = true;
        } else if (arg == "--help" || arg == "-h") {
            std::printf("Usage: xsx_shader_corpus_tool [--corpus-dir <dir>] [--scan-pe <pe>] "
                        "[--cache-dir <dir>] [--no-recompile] [--strict] [--llvm-diff <llvm-mc.exe>] "
                        "[--dump-hlsl <path>] [--out <file>]\n");
            return 0;
        }
    }

    if (!dump_hlsl_target.empty()) {
        std::ifstream in(dump_hlsl_target, std::ios::binary);
        if (!in) {
            std::fprintf(stderr, "[ERR] Cannot open '%s'\n", dump_hlsl_target.c_str());
            return 1;
        }
        const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        xsx::shader::ParsedShaderContainer parsed{};
        if (xsx::shader::ParseShaderContainer(bytes.data(), bytes.size(), xsx::shader::ShaderStage::Unknown, parsed)) {
            const auto& abi = parsed.root_abi;
            std::printf("// FSSM=%d wave32=%d slot=%d res_heap_s=%d samp_heap_s=%d rts0=%zu B\n",
                        abi.has_fssm_abi ? 1 : 0, abi.is_wave32 ? 1 : 0, abi.active_stage_slot,
                        abi.bindless_res_heap_sgpr, abi.bindless_samp_heap_sgpr, parsed.rts0_bytes.size());
            for (const auto& rt : abi.root_tables) {
                std::printf("//   RootTable param=%u sgpr=s%u is_samp=%d\n",
                            rt.root_param_index, rt.table_ptr_sgpr, rt.is_sampler_table ? 1 : 0);
            }
            for (const auto& tb : abi.table_bindings) {
                std::printf("//   TableBind class=0x%X psv_ty=%u kind=%u sp=%u reg=%u root=%u sgpr=s%u dwoff=%u dwords=%u stride=%u\n",
                            tb.rsrc_class, tb.psv_res_type, tb.psv_res_kind, tb.register_space, tb.shader_register,
                            tb.root_param_index, tb.table_ptr_sgpr, tb.table_dword_offset, tb.descriptor_dwords, tb.stride_or_dim);
            }
            for (const auto& rc : abi.root_constants) {
                std::printf("//   RootConst b%u sp%u root=%u sgpr=s%u n=%u\n",
                            rc.shader_register, rc.register_space, rc.root_param_index, rc.start_sgpr, rc.num_dwords);
            }
            for (const auto& rd : abi.root_descriptors) {
                std::printf("//   RootDesc kind=%u reg=%u sp=%u root=%u sgpr=s%u\n",
                            static_cast<unsigned>(rd.kind), rd.shader_register, rd.register_space, rd.root_param_index, rd.start_sgpr);
            }
            for (const auto& ss : abi.static_samplers) {
                std::printf("//   StaticSamp s%u sp%u flags=0x%X\n", ss.sampler_register, ss.register_space, ss.encoded_flags);
            }
        }
        xsx::shader::ShaderRecompiler rec;
        rec.Initialize("", 6u);
        const auto rr = rec.Recompile(bytes.data(), bytes.size(), xsx::shader::ShaderStage::Unknown);
        std::printf("// success=%d stage=%u debug='%s' dxil=%zu B dropped=%u flat_mask=0x%X\n%s\n",
                    rr.success ? 1 : 0, static_cast<unsigned>(rr.stage), rr.debug_entry_name.c_str(),
                    rr.dxil_bytecode.size(), rr.dropped_inst_count, rr.ps_flat_input_reg_mask,
                    rr.hlsl_source.c_str());
        if (!rr.diagnostic.empty()) {
            std::fprintf(stderr, "[DXC] %s\n", rr.diagnostic.c_str());
        }
        return rr.success ? 0 : 1;
    }

    if (!llvm_mc_path.empty() && !recompile_explicit && !strict_mode) {
        enable_recompile = false; // Reiner Decoder-Orakel-Modus ohne unnoetigen DXC-Durchlauf, sofern nicht angefordert
    }

    if (corpus_dirs.empty() && pe_files.empty()) {
        corpus_dirs.emplace_back("sandbox/shader_corpus");
    }

    xsx::shader::ShaderRecompiler recompiler;
    if (enable_recompile) {
        recompiler.Initialize(cache_dir, 6u);
        if (strict_mode) {
            recompiler.SetStrictValidation(true);
        }
    }
    xsx::shader::ShaderRecompiler* rec_ptr = enable_recompile ? &recompiler : nullptr;

    xsx::shader::ShaderCorpusReport report{};
    for (const auto& dir : corpus_dirs) {
        const std::size_t n = xsx::shader::ScanCorpusDirectory(dir, rec_ptr, report);
        std::printf("[INFO] Scanned corpus dir '%s' -> %zu blobs\n", dir.string().c_str(), n);
    }
    for (const auto& pe : pe_files) {
        const std::size_t n = xsx::shader::ScanEmbeddedDxbcInBinary(pe, rec_ptr, report);
        std::printf("[INFO] Scanned PE binary '%s' -> %zu unique embedded DXBC blobs\n", pe.string().c_str(), n);
    }

    std::string formatted = xsx::shader::FormatCorpusReport(report);

    bool llvm_ok = true;
    if (!llvm_mc_path.empty()) {
        std::vector<xsx::shader::LlvmIsaShaderEntry> diff_entries;
        for (const auto& dir : corpus_dirs) {
            (void)xsx::shader::CollectShadersFromDirectoryForDiff(dir, diff_entries);
        }
        for (const auto& pe : pe_files) {
            (void)xsx::shader::CollectShadersFromPeForDiff(pe, diff_entries);
        }
        xsx::shader::LlvmIsaDiffReport diff_rep{};
        llvm_ok = xsx::shader::VerifyCorpusAgainstLlvmMc(llvm_mc_path, diff_entries, diff_rep);
        formatted += xsx::shader::FormatLlvmIsaDiffReport(diff_rep);
    }

    std::printf("\n%s", formatted.c_str());

    if (!out_report_path.empty()) {
        std::error_code ec;
        if (out_report_path.has_parent_path()) {
            std::filesystem::create_directories(out_report_path.parent_path(), ec);
        }
        std::ofstream out(out_report_path, std::ios::binary | std::ios::trunc);
        if (out) {
            out.write(formatted.data(), static_cast<std::streamsize>(formatted.size()));
            std::printf("[INFO] Wrote report to '%s'\n", out_report_path.string().c_str());
        }
    }

    if (report.parse_failures != 0u) return 2;
    if (!llvm_mc_path.empty() && (report.unknown_rdna2_insts != 0u || !llvm_ok)) return 3;
    if (strict_mode && (report.recompile_failed != 0u || report.dropped_instructions_total != 0u ||
                        report.hlsl_switch_stmt_shaders != 0u || report.hlsl_wavesize64_shaders != 0u)) return 4;
    return 0;
}
