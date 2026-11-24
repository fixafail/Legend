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
                        "[--cache-dir <dir>] [--no-recompile] [--strict] [--llvm-diff <llvm-mc.exe>] [--out <file>]\n");
            return 0;
        }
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
