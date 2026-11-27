#include "shader/shader_corpus.h"
#include "shader/hlsl_emitter.h"
#include "shader/rdna2_decoder.h"
#include "shader/shader_cache.h"
#include "shader/ssa_ir.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

namespace xsx::shader {

namespace {

bool IsAsciiFourCC(const std::uint8_t* p) noexcept {
    for (int i = 0; i < 4; ++i) {
        const std::uint8_t c = p[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) return false;
    }
    return true;
}

std::uint32_t ReadLeU32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

ShaderStage InferStageFromFilename(const std::filesystem::path& p) noexcept {
    const std::string stem = p.stem().string();
    const auto pos = stem.rfind('_');
    if (pos == std::string::npos) return ShaderStage::Unknown;
    const std::string suf = stem.substr(pos + 1u);
    if (suf == "ps") return ShaderStage::Pixel;
    if (suf == "vs") return ShaderStage::Vertex;
    if (suf == "gs") return ShaderStage::Geometry;
    if (suf == "hs") return ShaderStage::Hull;
    if (suf == "ds") return ShaderStage::Domain;
    if (suf == "cs") return ShaderStage::Compute;
    if (suf == "ms") return ShaderStage::Mesh;
    if (suf == "as") return ShaderStage::Amplification;
    return ShaderStage::Unknown;
}

bool AppendLineWin32(const std::filesystem::path& path, const std::string& header_if_new, const std::string& line) noexcept {
    HANDLE h = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    const bool is_empty = GetFileSizeEx(h, &sz) && sz.QuadPart == 0;
    DWORD written = 0;
    BOOL ok = TRUE;
    if (is_empty && !header_if_new.empty()) {
        ok = WriteFile(h, header_if_new.data(), static_cast<DWORD>(header_if_new.size()), &written, nullptr);
    }
    if (ok && !line.empty()) {
        ok = WriteFile(h, line.data(), static_cast<DWORD>(line.size()), &written, nullptr);
    }
    CloseHandle(h);
    return ok == TRUE;
}

bool WriteBinaryAtomically(const std::filesystem::path& final_path, const void* data, std::size_t size) noexcept {
    std::filesystem::path tmp_path = final_path;
    tmp_path += L".tmp";
    HANDLE h = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(h, data, static_cast<DWORD>(size), &written, nullptr) &&
                    written == static_cast<DWORD>(size);
    CloseHandle(h);
    std::error_code ec;
    if (!ok) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    if (!MoveFileExW(tmp_path.c_str(), final_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::filesystem::remove(tmp_path, ec);
        return false;
    }
    return true;
}

std::size_t StageBucketIndex(ShaderStage st) noexcept {
    const auto v = static_cast<std::uint8_t>(st);
    return (v <= static_cast<std::uint8_t>(ShaderStage::Amplification)) ? static_cast<std::size_t>(v) : 8u;
}

const char* EncodingName(InstEncoding enc) noexcept {
    switch (enc) {
        case InstEncoding::Sop1: return "SOP1";
        case InstEncoding::Sop2: return "SOP2";
        case InstEncoding::Sopc: return "SOPC";
        case InstEncoding::Sopk: return "SOPK";
        case InstEncoding::Sopp: return "SOPP";
        case InstEncoding::Smem: return "SMEM";
        case InstEncoding::Vop1: return "VOP1";
        case InstEncoding::Vop2: return "VOP2";
        case InstEncoding::Vopc: return "VOPC";
        case InstEncoding::Vop3: return "VOP3";
        case InstEncoding::Vop3p: return "VOP3P";
        case InstEncoding::Vintrp: return "VINTRP";
        case InstEncoding::Ldsdir: return "LDSDIR";
        case InstEncoding::Mubuf: return "MUBUF";
        case InstEncoding::Mtbuf: return "MTBUF";
        case InstEncoding::Mimg: return "MIMG";
        case InstEncoding::Ds: return "DS";
        case InstEncoding::Flat: return "FLAT";
        case InstEncoding::Global: return "GLOBAL";
        case InstEncoding::Scratch: return "SCRATCH";
        case InstEncoding::Exp: return "EXP";
        default: return "UNKNOWN";
    }
}

} // namespace

void ShaderCorpusHarvester::SetDirectory(const std::filesystem::path& dir) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (corpus_dir_ != dir) {
        seen_keys_.clear();
        seen_layouts_.clear();
    }
    corpus_dir_ = dir;
    enabled_.store(!dir.empty(), std::memory_order_release);
}

std::filesystem::path ShaderCorpusHarvester::GetDirectory() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return corpus_dir_;
}

void ShaderCorpusHarvester::RecordLayoutLocked(const std::filesystem::path& dir, const std::string& key,
                                               const PipelineRootLayout& layout) noexcept {
    const std::string line = FormatCorpusLayoutLine(layout);
    const std::string record = line.substr(0u, line.find(' ', 3u));  // "L1 <fingerprint>"
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto path = dir / (key + ".layouts");
    {
        std::ifstream existing(path);
        for (std::string have; std::getline(existing, have);) {
            if (have.compare(0u, record.size(), record) == 0 && have.size() > record.size() &&
                have[record.size()] == ' ')
                return;  // Recorded by an earlier session.
        }
    }
    if (AppendLineWin32(path, std::string(), line + "\n")) layouts_written_.fetch_add(1u, std::memory_order_relaxed);
}

bool ShaderCorpusHarvester::RecordBlob(const void* data,
                                       std::size_t size,
                                       ShaderStage stage,
                                       const char* origin_tag,
                                       const PipelineRootLayout* layout) noexcept {
    if (!data || size == 0u || size > 64u * 1024u * 1024u) return false;
    total_seen_.fetch_add(1u, std::memory_order_relaxed);
    if (!enabled_.load(std::memory_order_acquire)) return false;

    const std::string sha_hex = Sha256ToHex(ComputeSha256(data, size));
    const std::string stage_str = ShaderStageName(stage);
    const std::string key = sha_hex + "_" + stage_str;

    std::filesystem::path dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (corpus_dir_.empty()) return false;
        if (layout) {
            char fp[24]{};
            std::snprintf(fp, sizeof(fp), ":%016llx", static_cast<unsigned long long>(layout->fingerprint));
            if (seen_layouts_.insert(key + fp).second) RecordLayoutLocked(corpus_dir_, key, *layout);
        }
        if (!seen_keys_.insert(key).second) {
            return true; // Bereits in dieser Sitzung erfasst
        }
        dir = corpus_dir_;
    }

    unique_harvested_.fetch_add(1u, std::memory_order_relaxed);
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const auto blob_path = dir / (key + ".dxbc");
    if (std::filesystem::exists(blob_path, ec)) {
        existing_on_disk_.fetch_add(1u, std::memory_order_relaxed);
        return true;
    }

    if (!WriteBinaryAtomically(blob_path, data, size)) {
        return false;
    }
    newly_written_.fetch_add(1u, std::memory_order_relaxed);

    ParsedShaderContainer parsed{};
    const bool parsed_ok = ParseShaderContainer(data, size, stage, parsed);
    const ShaderStage eff_stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : stage;

    char row[512]{};
    std::snprintf(row, sizeof(row), "%s\t%s\t%zu\t%s\t%zu\t%zu\t%zu\t%zu\t%u\t%s\n",
                  sha_hex.c_str(),
                  ShaderStageName(eff_stage),
                  size,
                  parsed_ok ? ContainerKindName(parsed.kind) : "ParseFailed",
                  parsed.rdna2_words.size(),
                  parsed.inputs.size(),
                  parsed.outputs.size(),
                  parsed.resources.size(),
                  parsed.has_rts0 ? 1u : 0u,
                  (origin_tag && origin_tag[0] != '\0') ? origin_tag : "-");

    static const std::string kHeader =
        "sha256\tstage\tsize_bytes\tcontainer_kind\trdna2_dwords\tinputs\toutputs\tresources\thas_rts0\torigin\n";
    {
        std::lock_guard<std::mutex> lock(mutex_);
        (void)AppendLineWin32(dir / L"manifest.tsv", kHeader, row);
    }
    return true;
}

ShaderCorpusStats ShaderCorpusHarvester::GetStats() const noexcept {
    ShaderCorpusStats s{};
    s.total_seen = total_seen_.load(std::memory_order_relaxed);
    s.unique_harvested = unique_harvested_.load(std::memory_order_relaxed);
    s.newly_written = newly_written_.load(std::memory_order_relaxed);
    s.existing_on_disk = existing_on_disk_.load(std::memory_order_relaxed);
    s.layouts_written = layouts_written_.load(std::memory_order_relaxed);
    return s;
}

std::string FormatCorpusLayoutLine(const PipelineRootLayout& layout) {
    char head[48]{};
    std::snprintf(head, sizeof(head), "L1 %016llx %u ", static_cast<unsigned long long>(layout.fingerprint),
                  (layout.resource_heap_indexed ? 1u : 0u) | (layout.sampler_heap_indexed ? 2u : 0u));
    std::string line = head;
    if (layout.param_dwords.empty()) line += '-';
    for (std::size_t i = 0u; i < layout.param_dwords.size(); ++i) {
        if (i) line += ',';
        line += std::to_string(layout.param_dwords[i]);
    }
    line += ' ';
    if (layout.direct.empty()) line += '-';
    for (std::size_t i = 0u; i < layout.direct.size(); ++i) {
        const auto& b = layout.direct[i];
        char entry[64]{};
        std::snprintf(entry, sizeof(entry), "%s%u:%u:%u:%u", i ? "," : "", b.index, static_cast<unsigned>(b.kind),
                      b.shader_register, b.space);
        line += entry;
    }
    return line;
}

bool ParseCorpusLayoutLine(const std::string& line, PipelineRootLayout& out) {
    out = {};
    std::istringstream in(line);
    std::string tag, fp_text, dwords_text, direct_text, rest;
    unsigned flags = 4u;
    if (!(in >> tag >> fp_text >> flags >> dwords_text >> direct_text) || (in >> rest) || tag != "L1" || flags > 3u ||
        fp_text.size() != 16u)
        return false;
    std::uint64_t fingerprint = 0;
    for (const char c : fp_text) {
        const int digit = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
        if (digit < 0) return false;
        fingerprint = (fingerprint << 4) | static_cast<std::uint64_t>(digit);
    }
    const auto split = [](const std::string& text) {
        std::vector<std::string> parts;
        if (text == "-") return parts;
        std::size_t begin = 0u;
        for (;;) {
            const auto end = text.find(',', begin);
            parts.push_back(text.substr(begin, end - begin));
            if (end == std::string::npos) break;
            begin = end + 1u;
        }
        return parts;
    };
    const auto number = [](const std::string& text, std::uint32_t limit, std::uint32_t& value) {
        if (text.empty() || text.size() > 10u) return false;
        std::uint64_t v = 0;
        for (const char c : text) {
            if (c < '0' || c > '9') return false;
            v = v * 10u + static_cast<unsigned>(c - '0');
        }
        if (v > limit) return false;
        value = static_cast<std::uint32_t>(v);
        return true;
    };
    std::vector<std::uint16_t> dwords;
    for (const auto& part : split(dwords_text)) {
        std::uint32_t v = 0;
        if (!number(part, 0xFFFFu, v)) return false;
        dwords.push_back(static_cast<std::uint16_t>(v));
    }
    // Same order as the runtime: every direct binding, then the user-data layout.
    for (const auto& part : split(direct_text)) {
        std::uint32_t fields[4]{};
        std::size_t begin = 0u;
        for (int f = 0; f < 4; ++f) {
            const auto end = part.find(':', begin);
            if ((f < 3) == (end == std::string::npos)) return false;
            if (!number(part.substr(begin, end - begin), f == 1 ? 3u : 0xFFFFFFFFu, fields[f])) return false;
            begin = end + 1u;
        }
        out.Add({fields[0], static_cast<ScarlettRootDescKind>(fields[1]), fields[2], fields[3]});
    }
    out.SetUserData(std::move(dwords), (flags & 1u) != 0u, (flags & 2u) != 0u);
    if (out.fingerprint != fingerprint) {
        out = {};
        return false;
    }
    return true;
}

std::vector<PipelineRootLayout> LoadCorpusLayouts(const std::filesystem::path& blob_path, std::uint32_t& rejected) {
    std::vector<PipelineRootLayout> layouts;
    auto path = blob_path;
    path.replace_extension(L".layouts");
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        PipelineRootLayout layout;
        if (!ParseCorpusLayoutLine(line, layout)) {
            ++rejected;
            continue;
        }
        const bool duplicate = std::any_of(layouts.begin(), layouts.end(),
                                           [&](const auto& l) { return l.fingerprint == layout.fingerprint; });
        if (!duplicate) layouts.push_back(std::move(layout));
    }
    return layouts;
}

void AnalyzeSingleBlob(const void* data,
                       std::size_t size,
                       ShaderStage stage_hint,
                       const std::string& label,
                       ShaderRecompiler* opt_recompiler,
                       ShaderCorpusReport& inout_report,
                       bool emit_only) noexcept {
    ++inout_report.total_blobs;
    ParsedShaderContainer parsed{};
    if (!ParseShaderContainer(data, size, stage_hint, parsed)) {
        ++inout_report.parse_failures;
        if (inout_report.failure_samples.size() < 16u) {
            inout_report.failure_samples.push_back(label + ": Parse failed (" + parsed.diagnostic + ")");
        }
        return;
    }

    const auto kind_idx = static_cast<std::size_t>(parsed.kind);
    if (kind_idx < std::size(inout_report.container_counts)) {
        ++inout_report.container_counts[kind_idx];
    }
    const ShaderStage eff_stage = (parsed.stage != ShaderStage::Unknown) ? parsed.stage : stage_hint;
    ++inout_report.stage_counts[StageBucketIndex(eff_stage)];

    std::vector<Rdna2Instruction> decoded_insts;
    if (!parsed.rdna2_words.empty()) {
        decoded_insts = DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32);
        inout_report.total_rdna2_insts += decoded_insts.size();
        for (const auto& ins : decoded_insts) {
            const auto enc_idx = static_cast<std::size_t>(ins.encoding);
            if (enc_idx < std::size(inout_report.encoding_counts)) {
                ++inout_report.encoding_counts[enc_idx];
            }
            const std::string mnem = ins.mnemonic.empty() ? "unknown" : ins.mnemonic;
            ++inout_report.mnemonic_histogram[mnem];
            if (ins.encoding == InstEncoding::Unknown) {
                ++inout_report.unknown_rdna2_insts;
                if (inout_report.unknown_word_samples.size() < 32u ||
                    inout_report.unknown_word_samples.find(ins.raw_words[0]) != inout_report.unknown_word_samples.end()) {
                    ++inout_report.unknown_word_samples[ins.raw_words[0]];
                }
            }
        }
    }

    if (opt_recompiler) {
        ++inout_report.recompile_attempted;
        const ShaderStage target_stage = (eff_stage != ShaderStage::Unknown) ? eff_stage : ShaderStage::Compute;
        const auto rr = opt_recompiler->Recompile(data, size, target_stage);
        if (!rr.hlsl_source.empty()) {
            if (rr.hlsl_source.find("switch (") != std::string::npos ||
                rr.hlsl_source.find("switch(") != std::string::npos) {
                ++inout_report.hlsl_switch_stmt_shaders;
            }
            if (rr.hlsl_source.find("[WaveSize(64)]") != std::string::npos) {
                ++inout_report.hlsl_wavesize64_shaders;
            }
        }
        if (rr.dropped_inst_count > 0u) {
            inout_report.dropped_instructions_total += rr.dropped_inst_count;
            ++inout_report.shaders_with_dropped_insts;
            for (const auto& kv : rr.dropped_mnemonics) {
                inout_report.dropped_mnemonic_histogram[kv.first] += kv.second;
            }
        }
        if (rr.success && !rr.dxil_bytecode.empty()) {
            ++inout_report.recompile_succeeded;
        } else {
            ++inout_report.recompile_failed;
            if (inout_report.failure_samples.size() < 16u) {
                inout_report.failure_samples.push_back(label + " [" + ShaderStageName(target_stage) + "]: " + rr.diagnostic);
            }
        }
    } else if (emit_only) {
        ++inout_report.recompile_attempted;
        const ShaderStage target_stage = (eff_stage != ShaderStage::Unknown) ? eff_stage : ShaderStage::Compute;
        const auto ssa = BuildSsaProgram(target_stage, decoded_insts);
        const auto hlsl = EmitHlslFromSsa(parsed, ssa, 6u);
        if (!hlsl.source.empty()) {
            if (hlsl.source.find("switch (") != std::string::npos ||
                hlsl.source.find("switch(") != std::string::npos) {
                ++inout_report.hlsl_switch_stmt_shaders;
            }
            if (hlsl.source.find("[WaveSize(64)]") != std::string::npos) {
                ++inout_report.hlsl_wavesize64_shaders;
            }
        }
        if (hlsl.dropped_instructions > 0u) {
            inout_report.dropped_instructions_total += hlsl.dropped_instructions;
            ++inout_report.shaders_with_dropped_insts;
            for (const auto& kv : hlsl.dropped_mnemonics) {
                inout_report.dropped_mnemonic_histogram[kv.first] += kv.second;
            }
        }
        if (!hlsl.source.empty()) {
            ++inout_report.recompile_succeeded;
        } else {
            ++inout_report.recompile_failed;
            if (inout_report.failure_samples.size() < 16u) {
                inout_report.failure_samples.push_back(label + " [" + ShaderStageName(target_stage) + "]: " + hlsl.first_drop_reason);
            }
        }
    }
}

namespace {

void MergeCorpusReport(ShaderCorpusReport& dst, const ShaderCorpusReport& src) {
    dst.total_blobs += src.total_blobs;
    dst.parse_failures += src.parse_failures;
    for (std::size_t i = 0; i < std::size(dst.container_counts); ++i) {
        dst.container_counts[i] += src.container_counts[i];
    }
    for (std::size_t i = 0; i < std::size(dst.stage_counts); ++i) {
        dst.stage_counts[i] += src.stage_counts[i];
    }
    for (std::size_t i = 0; i < std::size(dst.encoding_counts); ++i) {
        dst.encoding_counts[i] += src.encoding_counts[i];
    }
    dst.total_rdna2_insts += src.total_rdna2_insts;
    dst.unknown_rdna2_insts += src.unknown_rdna2_insts;
    dst.dropped_instructions_total += src.dropped_instructions_total;
    dst.shaders_with_dropped_insts += src.shaders_with_dropped_insts;
    dst.recompile_attempted += src.recompile_attempted;
    dst.recompile_succeeded += src.recompile_succeeded;
    dst.recompile_failed += src.recompile_failed;
    dst.hlsl_switch_stmt_shaders += src.hlsl_switch_stmt_shaders;
    dst.hlsl_wavesize64_shaders += src.hlsl_wavesize64_shaders;
    dst.layout_variants_attempted += src.layout_variants_attempted;
    dst.layout_variants_succeeded += src.layout_variants_succeeded;
    dst.layout_variants_failed += src.layout_variants_failed;
    dst.layout_records_rejected += src.layout_records_rejected;
    for (const auto& kv : src.mnemonic_histogram) {
        dst.mnemonic_histogram[kv.first] += kv.second;
    }
    for (const auto& kv : src.dropped_mnemonic_histogram) {
        dst.dropped_mnemonic_histogram[kv.first] += kv.second;
    }
    for (const auto& kv : src.unknown_word_samples) {
        if (dst.unknown_word_samples.size() < 32u ||
            dst.unknown_word_samples.find(kv.first) != dst.unknown_word_samples.end()) {
            dst.unknown_word_samples[kv.first] += kv.second;
        }
    }
    for (const auto& s : src.failure_samples) {
        if (dst.failure_samples.size() < 16u) {
            dst.failure_samples.push_back(s);
        }
    }
}

// The runtime translates a blob under the root layout of the pipeline that uses it. Translating
// the recorded layouts here fills the shader cache with exactly those variants.
void AnalyzeLayoutVariants(const std::vector<std::uint8_t>& blob, const std::filesystem::path& path,
                           ShaderRecompiler& recompiler, ShaderCorpusReport& report) noexcept {
    const auto layouts = LoadCorpusLayouts(path, report.layout_records_rejected);
    if (layouts.empty()) return;
    const ShaderStage hint = InferStageFromFilename(path);
    ParsedShaderContainer parsed{};
    ShaderStage target = hint;
    if (ParseShaderContainer(blob.data(), blob.size(), hint, parsed) && parsed.stage != ShaderStage::Unknown)
        target = parsed.stage;
    if (target == ShaderStage::Unknown) target = ShaderStage::Compute;
    for (const auto& layout : layouts) {
        ++report.layout_variants_attempted;
        const auto rr = recompiler.Recompile(blob.data(), blob.size(), target, &layout);
        if (rr.success && !rr.dxil_bytecode.empty()) {
            ++report.layout_variants_succeeded;
            continue;
        }
        ++report.layout_variants_failed;
        if (report.failure_samples.size() < 16u) {
            char fp[32]{};
            std::snprintf(fp, sizeof(fp), " layout=%016llx", static_cast<unsigned long long>(layout.fingerprint));
            report.failure_samples.push_back(path.filename().string() + fp + " [" + ShaderStageName(target) +
                                             "]: " + rr.diagnostic);
        }
    }
}

} // namespace

std::size_t ScanCorpusDirectory(const std::filesystem::path& corpus_dir,
                                ShaderRecompiler* opt_recompiler,
                                ShaderCorpusReport& inout_report,
                                bool emit_only) noexcept {
    std::error_code ec;
    if (!std::filesystem::exists(corpus_dir, ec)) return 0u;

    std::vector<std::filesystem::path> files;
    for (const auto& ent : std::filesystem::directory_iterator(corpus_dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        const auto ext = ent.path().extension().string();
        if (ext == ".dxbc" || ext == ".bin") {
            files.push_back(ent.path());
        }
    }
    std::sort(files.begin(), files.end());

    if ((!opt_recompiler && !emit_only) || files.size() < 8u) {
        std::size_t count = 0u;
        for (const auto& fp : files) {
            std::ifstream f(fp, std::ios::binary | std::ios::ate);
            if (!f) continue;
            const auto sz = f.tellg();
            if (sz <= 0 || sz > static_cast<std::streamoff>(64 * 1024 * 1024)) continue;
            std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
            f.seekg(0);
            if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) continue;
            AnalyzeSingleBlob(buf.data(), buf.size(), InferStageFromFilename(fp),
                              fp.filename().string(), opt_recompiler, inout_report, emit_only);
            if (opt_recompiler) AnalyzeLayoutVariants(buf, fp, *opt_recompiler, inout_report);
            ++count;
        }
        return count;
    }

    const unsigned hw = (std::max)(1u, std::thread::hardware_concurrency());
    const std::size_t worker_cnt = (std::min<std::size_t>)(files.size(), (std::min<unsigned>)(12u, hw));
    std::vector<ShaderCorpusReport> per_file(files.size());
    std::vector<std::uint8_t> valid_mask(files.size(), 0u);
    std::atomic<std::size_t> next_idx{0u};

    std::vector<std::thread> workers;
    workers.reserve(worker_cnt);
    for (std::size_t w = 0u; w < worker_cnt; ++w) {
        workers.emplace_back([&]() {
            for (;;) {
                const std::size_t idx = next_idx.fetch_add(1u, std::memory_order_relaxed);
                if (idx >= files.size()) break;
                const auto& fp = files[idx];
                std::ifstream f(fp, std::ios::binary | std::ios::ate);
                if (!f) continue;
                const auto sz = f.tellg();
                if (sz <= 0 || sz > static_cast<std::streamoff>(64 * 1024 * 1024)) continue;
                std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
                f.seekg(0);
                if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) continue;
                AnalyzeSingleBlob(buf.data(), buf.size(), InferStageFromFilename(fp),
                                  fp.filename().string(), opt_recompiler, per_file[idx], emit_only);
                if (opt_recompiler) AnalyzeLayoutVariants(buf, fp, *opt_recompiler, per_file[idx]);
                valid_mask[idx] = 1u;
            }
        });
    }
    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }

    std::size_t count = 0u;
    for (std::size_t idx = 0u; idx < files.size(); ++idx) {
        if (valid_mask[idx] != 0u) {
            MergeCorpusReport(inout_report, per_file[idx]);
            ++count;
        }
    }
    return count;
}

std::size_t ScanEmbeddedDxbcInBinary(const std::filesystem::path& pe_path,
                                     ShaderRecompiler* opt_recompiler,
                                     ShaderCorpusReport& inout_report,
                                     bool emit_only) noexcept {
    std::ifstream f(pe_path, std::ios::binary | std::ios::ate);
    if (!f) return 0u;
    const auto fsz = f.tellg();
    if (fsz < 64 || fsz > static_cast<std::streamoff>(512LL * 1024LL * 1024LL)) return 0u;

    std::vector<std::uint8_t> img(static_cast<std::size_t>(fsz));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(img.data()), fsz)) return 0u;

    std::unordered_set<std::string> dedup;
    std::size_t found = 0u;
    const std::string base_name = pe_path.filename().string();

    for (std::size_t off = 0u; off + 36u <= img.size(); off += 4u) {
        if (img[off] != 'D' || img[off + 1u] != 'X' || img[off + 2u] != 'B' || img[off + 3u] != 'C') {
            continue;
        }
        const std::uint32_t ver = ReadLeU32(img.data() + off + 20u);
        const std::uint32_t total_sz = ReadLeU32(img.data() + off + 24u);
        const std::uint32_t chunk_cnt = ReadLeU32(img.data() + off + 28u);
        if (ver != 1u || total_sz < 44u || total_sz > 8u * 1024u * 1024u ||
            chunk_cnt == 0u || chunk_cnt > 32u ||
            off + total_sz > img.size() ||
            32u + static_cast<std::size_t>(chunk_cnt) * 4u > total_sz) {
            continue;
        }

        bool valid_chunks = true;
        bool has_shader_chunk = false;
        for (std::uint32_t c = 0u; c < chunk_cnt; ++c) {
            const std::uint32_t coff = ReadLeU32(img.data() + off + 32u + static_cast<std::size_t>(c) * 4u);
            if (coff < 32u + chunk_cnt * 4u || coff + 8u > total_sz) {
                valid_chunks = false;
                break;
            }
            const std::uint8_t* ch = img.data() + off + coff;
            const std::uint32_t csz = ReadLeU32(ch + 4u);
            if (!IsAsciiFourCC(ch) || static_cast<std::uint64_t>(coff) + 8ULL + csz > total_sz) {
                valid_chunks = false;
                break;
            }
            if (std::memcmp(ch, "DXIL", 4) == 0 || std::memcmp(ch, "ACCC", 4) == 0 ||
                std::memcmp(ch, "PSV0", 4) == 0 || std::memcmp(ch, "SHEX", 4) == 0 ||
                std::memcmp(ch, "SHDR", 4) == 0) {
                has_shader_chunk = true;
            }
        }
        if (!valid_chunks || !has_shader_chunk) continue;

        const std::string sha = Sha256ToHex(ComputeSha256(img.data() + off, total_sz));
        if (dedup.insert(sha).second) {
            char label[160]{};
            std::snprintf(label, sizeof(label), "%s+0x%zx", base_name.c_str(), off);
            AnalyzeSingleBlob(img.data() + off, total_sz, ShaderStage::Unknown, label, opt_recompiler, inout_report, emit_only);
            ++found;
        }
        off += ((total_sz + 3u) & ~3u) - 4u;
    }
    return found;
}

std::string FormatCorpusReport(const ShaderCorpusReport& r) noexcept {
    std::ostringstream os;
    os << "=== XSX Shader Corpus Analysis Report ===\n";
    os << "Total shader blobs:   " << r.total_blobs << " (parse_failures=" << r.parse_failures << ")\n";
    os << "\n-- Container Kinds --\n";
    for (std::size_t i = 0; i < std::size(r.container_counts); ++i) {
        if (r.container_counts[i] == 0u) continue;
        os << "  " << ContainerKindName(static_cast<ContainerKind>(i)) << ": " << r.container_counts[i] << "\n";
    }
    os << "\n-- Shader Stages --\n";
    static constexpr ShaderStage kStages[9] = {
        ShaderStage::Pixel, ShaderStage::Vertex, ShaderStage::Geometry, ShaderStage::Hull,
        ShaderStage::Domain, ShaderStage::Compute, ShaderStage::Mesh, ShaderStage::Amplification,
        ShaderStage::Unknown};
    for (std::size_t i = 0; i < 9u; ++i) {
        if (r.stage_counts[i] == 0u) continue;
        os << "  " << ShaderStageName(kStages[i]) << ": " << r.stage_counts[i] << "\n";
    }
    os << "\n-- RDNA-2 (gfx10) ISA Coverage --\n";
    os << "  Decoded instructions: " << r.total_rdna2_insts
       << " (unknown=" << r.unknown_rdna2_insts;
    if (r.total_rdna2_insts > 0u) {
        const double cov = 100.0 * static_cast<double>(r.total_rdna2_insts - r.unknown_rdna2_insts) /
                           static_cast<double>(r.total_rdna2_insts);
        char pct[32]{};
        std::snprintf(pct, sizeof(pct), ", known=%.2f%%", cov);
        os << pct;
    }
    os << ")\n";
    for (std::size_t i = 0; i < std::size(r.encoding_counts); ++i) {
        if (r.encoding_counts[i] == 0u) continue;
        os << "    " << EncodingName(static_cast<InstEncoding>(i)) << ": " << r.encoding_counts[i] << "\n";
    }

    if (!r.mnemonic_histogram.empty()) {
        std::vector<std::pair<std::string, std::uint64_t>> top(
            r.mnemonic_histogram.begin(), r.mnemonic_histogram.end());
        std::sort(top.begin(), top.end(),
                  [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
        os << "\n-- Top Mnemonics --\n";
        const std::size_t limit = (std::min<std::size_t>)(25u, top.size());
        for (std::size_t i = 0; i < limit; ++i) {
            os << "  " << top[i].first << ": " << top[i].second << "\n";
        }
    }

    if (!r.unknown_word_samples.empty()) {
        os << "\n-- Unknown Opcode Samples (word0) --\n";
        for (const auto& kv : r.unknown_word_samples) {
            char hex[64]{};
            std::snprintf(hex, sizeof(hex), "  0x%08X (top6=0x%02X, top9=0x%03X): %llu\n",
                          kv.first, (kv.first >> 26) & 0x3Fu, (kv.first >> 23) & 0x1FFu,
                          static_cast<unsigned long long>(kv.second));
            os << hex;
        }
    }

    if (r.recompile_attempted > 0u) {
        os << "\n-- Batch Recompile Validation --\n";
        os << "  Attempted: " << r.recompile_attempted
           << " | Succeeded: " << r.recompile_succeeded
           << " | Failed: " << r.recompile_failed << "\n";
        os << "  Dropped instructions: " << r.dropped_instructions_total
           << " across " << r.shaders_with_dropped_insts << " shader(s)\n";
        os << "  Emitted switch() shaders:     " << r.hlsl_switch_stmt_shaders << "\n";
        os << "  Emitted [WaveSize(64)] count: " << r.hlsl_wavesize64_shaders << "\n";
        os << "  Recorded root layouts: Attempted: " << r.layout_variants_attempted
           << " | Succeeded: " << r.layout_variants_succeeded << " | Failed: " << r.layout_variants_failed
           << " | rejected records: " << r.layout_records_rejected << "\n";
    }
    if (!r.dropped_mnemonic_histogram.empty()) {
        std::vector<std::pair<std::string, std::uint64_t>> dtop(
            r.dropped_mnemonic_histogram.begin(), r.dropped_mnemonic_histogram.end());
        std::sort(dtop.begin(), dtop.end(),
                  [](const auto& a, const auto& b) { return a.second != b.second ? a.second > b.second : a.first < b.first; });
        os << "\n-- Dropped Mnemonics Breakdown --\n";
        const std::size_t dlimit = (std::min<std::size_t>)(60u, dtop.size());
        for (std::size_t i = 0; i < dlimit; ++i) {
            os << "  " << dtop[i].first << ": " << dtop[i].second << "\n";
        }
    }
    if (!r.failure_samples.empty()) {
        os << "\n-- Diagnostic Failure Samples --\n";
        for (const auto& s : r.failure_samples) {
            os << "  " << s << "\n";
        }
    }
    return os.str();
}

} // namespace xsx::shader
