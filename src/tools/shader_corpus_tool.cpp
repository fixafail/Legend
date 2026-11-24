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
    bool enable_recompile = true;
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
        } else if (arg == "--no-recompile") {
            enable_recompile = false;
        } else if (arg == "--strict") {
            strict_mode = true;
        } else if (arg == "--help" || arg == "-h") {
            std::printf("Usage: xsx_shader_corpus_tool [--corpus-dir <dir>] [--scan-pe <pe>] "
                        "[--cache-dir <dir>] [--no-recompile] [--strict] [--out <file>]\n");
            return 0;
        }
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

    const std::string formatted = xsx::shader::FormatCorpusReport(report);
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

    return (report.parse_failures == 0u) ? 0 : 2;
}
