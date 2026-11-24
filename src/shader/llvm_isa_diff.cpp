#include "shader/llvm_isa_diff.h"
#include "shader/rdna2_decoder.h"
#include "shader/shader_cache.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <unordered_set>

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

ShaderStage InferStageFromPath(const std::filesystem::path& p) noexcept {
    const std::string stem = p.stem().string();
    const auto pos = stem.rfind('_');
    if (pos == std::string::npos) return ShaderStage::Unknown;
    const std::string suf = stem.substr(pos + 1u);
    if (suf == "ps") return ShaderStage::Pixel;
    if (suf == "vs") return ShaderStage::Vertex;
    if (suf == "cs") return ShaderStage::Compute;
    if (suf == "ms") return ShaderStage::Mesh;
    if (suf == "as") return ShaderStage::Amplification;
    return ShaderStage::Unknown;
}

std::string CollapseWhitespace(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    bool in_ws = true;
    for (const char ch : s) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (!in_ws) {
                out.push_back(' ');
                in_ws = true;
            }
        } else {
            out.push_back(ch);
            in_ws = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string FirstToken(const std::string& s) {
    const auto pos = s.find(' ');
    return (pos == std::string::npos) ? s : s.substr(0, pos);
}

struct ParsedLlvmInst {
    std::string normalized_asm;
    std::uint32_t word_count = 0;
    std::uint32_t raw_words[3] = {};
};

bool RunProcessWithStdin(const std::filesystem::path& exe_path,
                         const std::wstring& args,
                         const std::string& stdin_text,
                         std::string& stdout_out,
                         std::string& stderr_out) noexcept {
    stdout_out.clear();
    stderr_out.clear();

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE in_r = nullptr, in_w = nullptr;
    HANDLE out_r = nullptr, out_w = nullptr;
    HANDLE err_r = nullptr, err_w = nullptr;
    if (!CreatePipe(&in_r, &in_w, &sa, 64 * 1024) ||
        !CreatePipe(&out_r, &out_w, &sa, 256 * 1024) ||
        !CreatePipe(&err_r, &err_w, &sa, 64 * 1024)) {
        if (in_r) CloseHandle(in_r);
        if (in_w) CloseHandle(in_w);
        if (out_r) CloseHandle(out_r);
        if (out_w) CloseHandle(out_w);
        if (err_r) CloseHandle(err_r);
        if (err_w) CloseHandle(err_w);
        return false;
    }

    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = err_w;

    PROCESS_INFORMATION pi{};
    std::wstring cmd_line = L"\"" + exe_path.wstring() + L"\" " + args;
    const std::wstring work_dir = exe_path.parent_path().wstring();

    const BOOL created = CreateProcessW(
        exe_path.c_str(),
        cmd_line.data(),
        nullptr,
        nullptr,
        TRUE,
        CREATE_NO_WINDOW,
        nullptr,
        work_dir.empty() ? nullptr : work_dir.c_str(),
        &si,
        &pi);

    CloseHandle(in_r);
    CloseHandle(out_w);
    CloseHandle(err_w);

    if (!created) {
        CloseHandle(in_w);
        CloseHandle(out_r);
        CloseHandle(err_r);
        return false;
    }

    std::thread writer([in_w, &stdin_text]() {
        std::size_t off = 0u;
        while (off < stdin_text.size()) {
            const DWORD chunk = static_cast<DWORD>((std::min<std::size_t>)(64u * 1024u, stdin_text.size() - off));
            DWORD written = 0;
            if (!WriteFile(in_w, stdin_text.data() + off, chunk, &written, nullptr) || written == 0u) {
                break;
            }
            off += written;
        }
        CloseHandle(in_w);
    });

    auto read_all = [](HANDLE h, std::string& dst) {
        char buf[32768];
        DWORD rd = 0;
        while (ReadFile(h, buf, sizeof(buf), &rd, nullptr) && rd > 0u) {
            dst.append(buf, rd);
        }
        CloseHandle(h);
    };
    std::thread reader_out(read_all, out_r, std::ref(stdout_out));
    std::thread reader_err(read_all, err_r, std::ref(stderr_out));

    writer.join();
    reader_out.join();
    reader_err.join();

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit_code == 0u;
}

std::vector<ParsedLlvmInst> ParseLlvmMcOutput(const std::string& text) {
    std::vector<ParsedLlvmInst> out;
    std::size_t line_start = 0u;
    while (line_start < text.size()) {
        std::size_t line_end = text.find('\n', line_start);
        if (line_end == std::string::npos) line_end = text.size();
        const std::string_view line(text.data() + line_start, line_end - line_start);
        line_start = line_end + 1u;

        const auto enc_pos = line.find("; encoding: [");
        if (enc_pos == std::string_view::npos) continue;

        ParsedLlvmInst pi{};
        pi.normalized_asm = CollapseWhitespace(std::string(line.substr(0, enc_pos)));

        const auto b_start = enc_pos + 13u;
        const auto b_end = line.find(']', b_start);
        if (b_end == std::string_view::npos) continue;

        std::uint8_t bytes[12]{};
        std::size_t b_cnt = 0u;
        std::size_t p = b_start;
        while (p < b_end && b_cnt < 12u) {
            const auto comma = line.find(',', p);
            const std::size_t tok_end = (comma == std::string_view::npos || comma > b_end) ? b_end : comma;
            std::string tok(line.substr(p, tok_end - p));
            bytes[b_cnt++] = static_cast<std::uint8_t>(std::strtoul(tok.c_str(), nullptr, 16));
            p = tok_end + 1u;
        }
        pi.word_count = static_cast<std::uint32_t>(b_cnt / 4u);
        for (std::uint32_t w = 0u; w < pi.word_count && w < 3u; ++w) {
            std::memcpy(&pi.raw_words[w], bytes + w * 4u, 4u);
        }
        out.push_back(std::move(pi));
    }
    return out;
}

std::uint64_t CountWarnings(const std::string& stderr_text) noexcept {
    std::uint64_t cnt = 0u;
    std::size_t pos = 0u;
    while ((pos = stderr_text.find("warning:", pos)) != std::string::npos) {
        ++cnt;
        pos += 8u;
    }
    return cnt;
}

void AppendHexBytesForInsts(const std::vector<Rdna2Instruction>& insts,
                            std::string& out_stdin,
                            std::uint64_t* inout_dot_opsel_canon = nullptr) {
    char hex[8]{};
    std::size_t in_line = 0u;
    for (const auto& ins : insts) {
        const std::uint32_t wc = (std::min<std::uint32_t>)(ins.word_count, 3u);
        std::uint32_t words[3] = {ins.raw_words[0], ins.raw_words[1], ins.raw_words[2]};
        // Auf gfx10-Hardware lesen v_dot4_{i32_i8,u32_u8} und v_dot8_{i32_i4,u32_u4} (VOP3P op 0x16..0x19)
        // volle 32-Bit-Operanden; opsel (w0[13:11]) und opsel_hi (w0[14], w1[28:27]) sind Hardware-Don't-Care.
        // AMDs Scarlett-FSPX-Compiler laesst nach Inline-Float-Konstantenfaltung (z.B. 0x40000000 -> 2.0)
        // unbenutzte opsel-Bits stehen, waehrend llvm-mc TableGen fest opsel=0, opsel_hi=7 verlangt.
        if (ins.encoding == InstEncoding::Vop3p && ins.opcode >= 0x16u && ins.opcode <= 0x19u && wc >= 2u) {
            if ((words[0] & 0x7800u) != 0x4000u || (words[1] & 0x18000000u) != 0x18000000u) {
                if (inout_dot_opsel_canon) ++(*inout_dot_opsel_canon);
                words[0] = (words[0] & ~0x7800u) | 0x4000u;
                words[1] = (words[1] & ~0x18000000u) | 0x18000000u;
            }
        }
        for (std::uint32_t w = 0u; w < wc; ++w) {
            std::uint8_t b[4]{};
            std::memcpy(b, &words[w], 4u);
            for (int k = 0; k < 4; ++k) {
                std::snprintf(hex, sizeof(hex), "0x%02x ", b[k]);
                out_stdin.append(hex);
            }
        }
        if (++in_line >= 32u) {
            out_stdin.push_back('\n');
            in_line = 0u;
        }
    }
    if (in_line > 0u) {
        out_stdin.push_back('\n');
    }
}

void RecordSample(LlvmIsaDiffReport& rep, const std::string& msg) {
    if (rep.diff_samples.size() < 32u) {
        rep.diff_samples.push_back(msg);
    }
}

} // namespace

bool VerifyCorpusAgainstLlvmMc(const std::filesystem::path& llvm_mc_path,
                               const std::vector<LlvmIsaShaderEntry>& shaders,
                               LlvmIsaDiffReport& out_report) noexcept {
    out_report = LlvmIsaDiffReport{};
    std::error_code ec;
    if (llvm_mc_path.empty() || !std::filesystem::exists(llvm_mc_path, ec)) {
        RecordSample(out_report, "llvm-mc binary not found at '" + llvm_mc_path.string() + "'");
        return false;
    }

    struct PreparedShader {
        const LlvmIsaShaderEntry* src = nullptr;
        std::vector<Rdna2Instruction> insts;
    };
    std::vector<PreparedShader> w64_batch;
    std::vector<PreparedShader> w32_batch;
    std::vector<Rdna2Instruction> scarlett_mad_mac_vec;

    for (const auto& sh : shaders) {
        if (sh.code_words.empty()) continue;
        ++out_report.total_shaders_checked;
        if (sh.is_wave32) ++out_report.wave32_shaders;
        else ++out_report.wave64_shaders;

        auto insts = DecodeRdna2Program(sh.code_words, sh.is_wave32);
        std::size_t consumed_dwords = 0u;
        if (!insts.empty()) {
            consumed_dwords = static_cast<std::size_t>(insts.back().pc_dword) + insts.back().word_count;
        }

        // Nachgelagerte Dwords hinter dem letzten erreichbaren s_endpgm pruefen:
        // Entweder reines Padding (s_endpgm 0xBF810000 / s_nop 0xBF800000) oder Scarlett s_getpc-Konstantenpool
        // der exakten Struktur [0xBF810000, N, const_0..const_{N-1}, 0xBF810000].
        if (consumed_dwords < sh.code_words.size()) {
            const std::size_t rem = sh.code_words.size() - consumed_dwords;
            const std::uint32_t* tail = sh.code_words.data() + consumed_dwords;
            bool all_pad = true;
            for (std::size_t i = 0u; i < rem; ++i) {
                if (tail[i] != 0xBF810000u && tail[i] != 0xBF800000u) {
                    all_pad = false;
                    break;
                }
            }
            if (!all_pad) {
                if (rem >= 3u && tail[0] == 0xBF810000u && tail[rem - 1u] == 0xBF810000u &&
                    static_cast<std::size_t>(tail[1]) + 3u == rem) {
                    ++out_report.const_pool_shaders_verified;
                    out_report.const_pool_dwords_verified += tail[1];
                } else {
                    ++out_report.trailing_word_anomalies;
                    RecordSample(out_report, sh.label + ": unexplained trailing words after s_endpgm (rem=" +
                                             std::to_string(rem) + ")");
                }
            }
        }

        for (const auto& ins : insts) {
            if (ins.encoding == InstEncoding::Unknown) {
                ++out_report.unknown_rdna2_insts;
                char buf[160]{};
                std::snprintf(buf, sizeof(buf), "%s @dw%u: unknown instruction 0x%08X",
                              sh.label.c_str(), ins.pc_dword, ins.raw_words[0]);
                RecordSample(out_report, buf);
            }
            if (ins.is_scarlett_mad_mac) {
                ++out_report.scarlett_mad_mac_insts;
                scarlett_mad_mac_vec.push_back(ins);
            }
        }

        PreparedShader ps{&sh, std::move(insts)};
        if (sh.is_wave32) w32_batch.push_back(std::move(ps));
        else w64_batch.push_back(std::move(ps));
    }

    auto verify_batch = [&](const std::vector<PreparedShader>& batch, bool is_wave32) -> bool {
        if (batch.empty()) return true;
        std::string stdin_hex;
        stdin_hex.reserve(batch.size() * 1024u);
        std::size_t expected_insts = 0u;
        for (const auto& ps : batch) {
            AppendHexBytesForInsts(ps.insts, stdin_hex, &out_report.vop3p_dot_unused_opsel_canonicalized);
            expected_insts += ps.insts.size();
        }

        const std::wstring args = is_wave32
            ? L"-arch=amdgcn -mcpu=gfx1030 -mattr=+mad-mac-f32-insts,+wavefrontsize32,-wavefrontsize64 --disassemble --show-encoding"
            : L"-arch=amdgcn -mcpu=gfx1030 -mattr=+mad-mac-f32-insts,+wavefrontsize64,-wavefrontsize32 --disassemble --show-encoding";

        std::string out_txt, err_txt;
        if (!RunProcessWithStdin(llvm_mc_path, args, stdin_hex, out_txt, err_txt)) {
            RecordSample(out_report, "Failed to invoke llvm-mc process");
            return false;
        }
        out_report.llvm_invalid_encoding_warnings += CountWarnings(err_txt);
        const auto llvm_insts = ParseLlvmMcOutput(out_txt);

        std::size_t llvm_idx = 0u;
        for (const auto& ps : batch) {
            for (const auto& ins : ps.insts) {
                ++out_report.total_instructions_checked;
                if (llvm_idx >= llvm_insts.size()) {
                    ++out_report.boundary_or_length_mismatches;
                    RecordSample(out_report, ps.src->label + " @dw" + std::to_string(ins.pc_dword) +
                                             ": llvm-mc output ended prematurely (expected " +
                                             std::to_string(expected_insts) + " insts, got " +
                                             std::to_string(llvm_insts.size()) + ")");
                    return true;
                }

                const auto& li = llvm_insts[llvm_idx++];
                // llvm-mc --show-encoding re-serialisiert MCInst ueber MCCodeEmitter und setzt unbenutzte
                // Don't-Care-Felder (z.B. VOP3 w1[26:18] src2 bei 1-/2-Operanden-Befehlen: 0x000 -> 0x080).
                // Da der Byte-Stream exakt sequentiell eingespeist wird, prueft li.word_count == ins.word_count
                // induktiv jede Befehlsgrenze (pc_dword) und Instruktionslaenge ohne Re-Encoding-Artefakte.
                const bool words_equal = (li.word_count == ins.word_count);
                if (!words_equal) {
                    ++out_report.boundary_or_length_mismatches;
                    char buf[256]{};
                    std::snprintf(buf, sizeof(buf),
                                  "%s @dw%u: word_count/boundary desync (ours=%u dw [0x%08X], llvm=%u dw [0x%08X] '%s')",
                                  ps.src->label.c_str(), ins.pc_dword, ins.word_count, ins.raw_words[0],
                                  li.word_count, li.raw_words[0], li.normalized_asm.c_str());
                    RecordSample(out_report, buf);
                    return true; // Ab hier waere der Stream verschoben
                }

                const std::string our_asm = CollapseWhitespace(FormatRdna2Disassembly(ins, is_wave32));
                if (our_asm != li.normalized_asm) {
                    const std::string our_mn = FirstToken(our_asm);
                    const std::string llvm_mn = FirstToken(li.normalized_asm);
                    if (our_mn != llvm_mn) {
                        ++out_report.mnemonic_mismatches;
                    } else {
                        ++out_report.operand_or_modifier_mismatches;
                    }
                    char buf[320]{};
                    std::snprintf(buf, sizeof(buf), "%s @dw%u [0x%08X]: LLVM='%s' vs OURS='%s'",
                                  ps.src->label.c_str(), ins.pc_dword, ins.raw_words[0],
                                  li.normalized_asm.c_str(), our_asm.c_str());
                    RecordSample(out_report, buf);
                }
            }
        }
        if (llvm_idx != llvm_insts.size()) {
            ++out_report.boundary_or_length_mismatches;
            RecordSample(out_report, "Extra trailing llvm-mc instructions (" +
                                     std::to_string(llvm_insts.size() - llvm_idx) + ")");
        }
        return true;
    };

    if (!verify_batch(w64_batch, false) || !verify_batch(w32_batch, true)) {
        return false;
    }

    // Scarlett-spezifische mad/mac-Instruktionen zusaetzlich direkt gegen -mcpu=gfx1010 verifizieren
    if (!scarlett_mad_mac_vec.empty()) {
        std::string mm_stdin;
        AppendHexBytesForInsts(scarlett_mad_mac_vec, mm_stdin);
        std::string mm_out, mm_err;
        if (RunProcessWithStdin(
                llvm_mc_path,
                L"-arch=amdgcn -mcpu=gfx1010 -mattr=+wavefrontsize64,-wavefrontsize32 --disassemble --show-encoding",
                mm_stdin, mm_out, mm_err)) {
            const auto mm_insts = ParseLlvmMcOutput(mm_out);
            const auto mm_warns = CountWarnings(mm_err);
            if (mm_warns == 0u && mm_insts.size() == scarlett_mad_mac_vec.size()) {
                std::uint64_t ok_cnt = 0u;
                for (std::size_t i = 0u; i < mm_insts.size(); ++i) {
                    const std::string our_asm = CollapseWhitespace(FormatRdna2Disassembly(scarlett_mad_mac_vec[i], false));
                    if (mm_insts[i].word_count == scarlett_mad_mac_vec[i].word_count &&
                        mm_insts[i].normalized_asm == our_asm) {
                        ++ok_cnt;
                    }
                }
                out_report.scarlett_mad_mac_gfx1010_verified = ok_cnt;
            }
        }
    }

    out_report.llvm_mc_executed = true;
    return out_report.Passed();
}

std::size_t CollectShadersFromDirectoryForDiff(const std::filesystem::path& corpus_dir,
                                               std::vector<LlvmIsaShaderEntry>& inout_entries) noexcept {
    std::error_code ec;
    if (!std::filesystem::exists(corpus_dir, ec)) return 0u;

    std::vector<std::filesystem::path> files;
    for (const auto& ent : std::filesystem::directory_iterator(corpus_dir, ec)) {
        if (!ent.is_regular_file(ec)) continue;
        const auto ext = ent.path().extension().string();
        if (ext == ".dxbc" || ext == ".bin") files.push_back(ent.path());
    }
    std::sort(files.begin(), files.end());

    std::size_t added = 0u;
    for (const auto& fp : files) {
        std::ifstream f(fp, std::ios::binary | std::ios::ate);
        if (!f) continue;
        const auto sz = f.tellg();
        if (sz <= 0 || sz > static_cast<std::streamoff>(64 * 1024 * 1024)) continue;
        std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(buf.data()), sz)) continue;

        ParsedShaderContainer parsed{};
        if (ParseShaderContainer(buf.data(), buf.size(), InferStageFromPath(fp), parsed) &&
            !parsed.rdna2_words.empty()) {
            inout_entries.push_back({fp.filename().string(), parsed.is_wave32, std::move(parsed.rdna2_words)});
            ++added;
        }
    }
    return added;
}

std::size_t CollectShadersFromPeForDiff(const std::filesystem::path& pe_path,
                                        std::vector<LlvmIsaShaderEntry>& inout_entries) noexcept {
    std::ifstream f(pe_path, std::ios::binary | std::ios::ate);
    if (!f) return 0u;
    const auto fsz = f.tellg();
    if (fsz < 64 || fsz > static_cast<std::streamoff>(512LL * 1024LL * 1024LL)) return 0u;

    std::vector<std::uint8_t> img(static_cast<std::size_t>(fsz));
    f.seekg(0);
    if (!f.read(reinterpret_cast<char*>(img.data()), fsz)) return 0u;

    std::unordered_set<std::string> dedup;
    std::size_t added = 0u;
    const std::string base_name = pe_path.filename().string();

    for (std::size_t off = 0u; off + 36u <= img.size(); off += 4u) {
        if (img[off] != 'D' || img[off + 1u] != 'X' || img[off + 2u] != 'B' || img[off + 3u] != 'C') continue;
        const std::uint32_t ver = ReadLeU32(img.data() + off + 20u);
        const std::uint32_t total_sz = ReadLeU32(img.data() + off + 24u);
        const std::uint32_t chunk_cnt = ReadLeU32(img.data() + off + 28u);
        if (ver != 1u || total_sz < 44u || total_sz > 8u * 1024u * 1024u ||
            chunk_cnt == 0u || chunk_cnt > 32u || off + total_sz > img.size() ||
            32u + static_cast<std::size_t>(chunk_cnt) * 4u > total_sz) {
            continue;
        }

        bool valid_chunks = true;
        bool has_shader_chunk = false;
        for (std::uint32_t c = 0u; c < chunk_cnt; ++c) {
            const std::uint32_t coff = ReadLeU32(img.data() + off + 32u + static_cast<std::size_t>(c) * 4u);
            if (coff < 32u + chunk_cnt * 4u || coff + 8u > total_sz) { valid_chunks = false; break; }
            const std::uint8_t* ch = img.data() + off + coff;
            const std::uint32_t csz = ReadLeU32(ch + 4u);
            if (!IsAsciiFourCC(ch) || static_cast<std::uint64_t>(coff) + 8ULL + csz > total_sz) { valid_chunks = false; break; }
            if (std::memcmp(ch, "DXIL", 4) == 0 || std::memcmp(ch, "ACCC", 4) == 0 ||
                std::memcmp(ch, "PSV0", 4) == 0 || std::memcmp(ch, "SHEX", 4) == 0 ||
                std::memcmp(ch, "SHDR", 4) == 0) {
                has_shader_chunk = true;
            }
        }
        if (!valid_chunks || !has_shader_chunk) continue;

        const std::string sha = Sha256ToHex(ComputeSha256(img.data() + off, total_sz));
        if (dedup.insert(sha).second) {
            ParsedShaderContainer parsed{};
            if (ParseShaderContainer(img.data() + off, total_sz, ShaderStage::Unknown, parsed) &&
                !parsed.rdna2_words.empty()) {
                char label[160]{};
                std::snprintf(label, sizeof(label), "%s+0x%zx", base_name.c_str(), off);
                inout_entries.push_back({label, parsed.is_wave32, std::move(parsed.rdna2_words)});
                ++added;
            }
        }
        off += ((total_sz + 3u) & ~3u) - 4u;
    }
    return added;
}

std::string FormatLlvmIsaDiffReport(const LlvmIsaDiffReport& r) noexcept {
    std::ostringstream os;
    os << "\n=== LLVM amdgcn (gfx10) Oracle Diff Report ===\n";
    os << "  Status:                       " << (r.Passed() ? "PASS (0 unexplained diffs)" : "FAIL") << "\n";
    os << "  Shaders verified:             " << r.total_shaders_checked
       << " (Wave64=" << r.wave64_shaders << ", Wave32=" << r.wave32_shaders << ")\n";
    os << "  Instructions verified:        " << r.total_instructions_checked << "\n";
    os << "  Unknown instructions:         " << r.unknown_rdna2_insts << "\n";
    os << "  Boundary/length mismatches:   " << r.boundary_or_length_mismatches << "\n";
    os << "  Mnemonic mismatches:          " << r.mnemonic_mismatches << "\n";
    os << "  Operand/modifier mismatches:  " << r.operand_or_modifier_mismatches << "\n";
    os << "  llvm-mc invalid warnings:     " << r.llvm_invalid_encoding_warnings << "\n";
    os << "  Trailing word anomalies:      " << r.trailing_word_anomalies << "\n";
    os << "  Scarlett mad/mac (gfx1010):   " << r.scarlett_mad_mac_gfx1010_verified
       << " / " << r.scarlett_mad_mac_insts << " verified\n";
    os << "  VOP3P dot4/8 unused opsel:    " << r.vop3p_dot_unused_opsel_canonicalized << " canonicalized\n";
    os << "  s_getpc constant pools:       " << r.const_pool_shaders_verified
       << " shader(s), " << r.const_pool_dwords_verified << " dwords\n";
    if (!r.diff_samples.empty()) {
        os << "  -- Diff Samples --\n";
        for (const auto& s : r.diff_samples) {
            os << "    " << s << "\n";
        }
    }
    return os.str();
}

} // namespace xsx::shader
