#include "shader/dxbc_container.h"
#include "shader/guest_effects.h"
#include "shader/hlsl_emitter.h"
#include "shader/llvm_isa_diff.h"
#include "shader/native_compute_optimizer.h"
#include "shader/rdna2_decoder.h"
#include "shader/shader_corpus.h"
#include "shader/shader_recompiler.h"
#include "shader/ssa_ir.h"
#include "shader/wave64_classifier.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {
int PreparePixel(const std::filesystem::path& input_path, const std::filesystem::path& cache_dir,
                 const std::filesystem::path& output_path) {
    if (cache_dir.empty()) {
        std::fprintf(stderr, "[ERR] --prepare-native-pixel requires --cache-dir\n");
        return 2;
    }
    std::ifstream in(input_path, std::ios::binary | std::ios::ate);
    const std::streamoff size = in.tellg();
    if (size <= 0 || size > 256 * 1024 * 1024) {
        std::fprintf(stderr, "[ERR] Cannot read pixel shader '%s'\n", input_path.string().c_str());
        return 1;
    }
    std::vector<std::uint8_t> input(static_cast<std::size_t>(size));
    if (!in.seekg(0).read(reinterpret_cast<char*>(input.data()), size)) return 1;
    in.close();
    xsx::shader::ShaderDiskCache cache;
    cache.SetDirectory(cache_dir / "native_pixel");
    const auto compiled = xsx::shader::PreparedNativePixel(cache, input, true);
    cache.ClearMemoryCache();
    const auto saved = compiled ? xsx::shader::PreparedNativePixel(cache, input) : nullptr;
    if (!saved || saved->digest != compiled->digest) {
        std::fprintf(stderr, "[ERR] Failed to prepare and verify a persistent native pixel variant\n");
        return 1;
    }
    if (!output_path.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(output_path, ec) && std::filesystem::equivalent(input_path, output_path, ec)) {
            std::fprintf(stderr, "[ERR] Input and export must be separate files\n");
            return 2;
        }
        std::ofstream out(output_path, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(saved->bytes.data()), static_cast<std::streamsize>(saved->bytes.size()));
        out.close();
        if (!out) {
            std::fprintf(stderr, "[ERR] Failed to export '%s'\n", output_path.string().c_str());
            return 1;
        }
    }
    const auto original_hash = xsx::shader::ComputeSha256(input.data(), input.size());
    std::printf("[INFO] Prepared native pixel: %zu -> %zu bytes, SHA256 %s -> %s\n",
        input.size(), saved->bytes.size(), xsx::shader::Sha256ToHex(original_hash).c_str(),
        xsx::shader::Sha256ToHex(saved->digest).c_str());
    return 0;
}
struct AbiAudit {
    std::uint64_t blobs = 0, parse_failures = 0;
    std::uint64_t fspx = 0, fspx_root_map = 0;
    std::uint64_t compute = 0, class_a = 0, class_b = 0, class_c = 0;
    std::uint64_t reason_readfirstlane_or_lane = 0, reason_barrier_half_divergence = 0, lds_raw_barriers = 0;
    std::uint64_t table_bindings = 0, table_bindings_without_psv = 0;
    std::uint64_t table_sgpr_reads = 0, table_base_missing = 0;
    std::uint64_t emitter_structural_failures = 0, dropped_instructions = 0;
    // FSSM compute: exact LDS bytes (StageHeader +0x5C) against COMPUTE_PGM_RSRC2.LDS_SIZE blocks.
    std::uint64_t lds_rsrc_pairs[2] = {}, lds_match_256[2] = {}, lds_match_512[2] = {};
    std::uint64_t fspx_lds_w32 = 0, fspx_lds_w64 = 0;
    // Lane-mask uses a per-lane representation cannot reproduce, per group:
    // 0 compute split wave64 (not class C), 1 compute wave32/single half, 2 graphics wave64, 3 graphics wave32.
    std::uint64_t mask_group_total[4] = {}, mask_group_any[4] = {}, mask_reason[4][5] = {};
    // Memory model: guest barriers in programs with global writes, coherent (GLC) non-atomic accesses.
    std::uint64_t compute_barrier_global_writes = 0, mesh_barrier_global_writes = 0, mesh_barrier_global_writes_no_lds = 0;
    std::uint64_t glc_shaders_compute = 0, glc_shaders_graphics = 0;
    // Scalar loads through an address no provenance explains (heap-index pointer model), over all
    // programs and over loose heap-indexing programs without and with their heap bases.
    std::uint64_t untracked_programs = 0, untracked_loads = 0, untracked_bvh_programs = 0;
    std::uint64_t fspx_heap_users = 0, fspx_heap_untracked_unbound = 0, fspx_heap_untracked_programs = 0,
                  fspx_heap_untracked_loads = 0;
    std::vector<std::string> samples;

    void Merge(const AbiAudit& o) {
        blobs += o.blobs; parse_failures += o.parse_failures; fspx += o.fspx; fspx_root_map += o.fspx_root_map;
        compute += o.compute; class_a += o.class_a; class_b += o.class_b; class_c += o.class_c;
        reason_readfirstlane_or_lane += o.reason_readfirstlane_or_lane;
        reason_barrier_half_divergence += o.reason_barrier_half_divergence; lds_raw_barriers += o.lds_raw_barriers;
        table_bindings += o.table_bindings; table_bindings_without_psv += o.table_bindings_without_psv;
        table_sgpr_reads += o.table_sgpr_reads; table_base_missing += o.table_base_missing;
        emitter_structural_failures += o.emitter_structural_failures; dropped_instructions += o.dropped_instructions;
        for (int w = 0; w < 2; ++w) {
            lds_rsrc_pairs[w] += o.lds_rsrc_pairs[w];
            lds_match_256[w] += o.lds_match_256[w];
            lds_match_512[w] += o.lds_match_512[w];
        }
        fspx_lds_w32 += o.fspx_lds_w32; fspx_lds_w64 += o.fspx_lds_w64;
        for (int g = 0; g < 4; ++g) {
            mask_group_total[g] += o.mask_group_total[g];
            mask_group_any[g] += o.mask_group_any[g];
            for (int r = 0; r < 5; ++r) mask_reason[g][r] += o.mask_reason[g][r];
        }
        compute_barrier_global_writes += o.compute_barrier_global_writes;
        mesh_barrier_global_writes += o.mesh_barrier_global_writes;
        mesh_barrier_global_writes_no_lds += o.mesh_barrier_global_writes_no_lds;
        glc_shaders_compute += o.glc_shaders_compute; glc_shaders_graphics += o.glc_shaders_graphics;
        untracked_programs += o.untracked_programs; untracked_loads += o.untracked_loads;
        untracked_bvh_programs += o.untracked_bvh_programs;
        fspx_heap_users += o.fspx_heap_users; fspx_heap_untracked_unbound += o.fspx_heap_untracked_unbound;
        fspx_heap_untracked_programs += o.fspx_heap_untracked_programs;
        fspx_heap_untracked_loads += o.fspx_heap_untracked_loads;
        for (const auto& s : o.samples) if (samples.size() < 24u) samples.push_back(s);
    }
};

// Loose programs indexing the heaps directly get their heap base SGPRs from the pipeline's root
// signature: they follow every root parameter in user data, the resource heap base before the
// sampler heap base. Offline there is no signature, so this assumes either that its heap flags
// equal the program's heap use, or that both flags are set; both make the bases the last user SGPRs.
bool AssumeFspxHeapBases(xsx::shader::ParsedShaderContainer& parsed, bool both_flags) {
    auto& abi = parsed.root_abi;
    if (parsed.kind != xsx::shader::ContainerKind::ScarlettAcccFspx || !(abi.uses_resource_heap || abi.uses_sampler_heap) ||
        abi.bindless_res_heap_sgpr >= 0 || abi.bindless_samp_heap_sgpr >= 0)
        return false;
    const bool res = both_flags || abi.uses_resource_heap;
    const bool smp = both_flags || abi.uses_sampler_heap;
    const std::uint32_t heaps = (res ? 1u : 0u) + (smp ? 1u : 0u);
    if (abi.compute_user_sgprs < heaps) return false;
    auto next = static_cast<std::int32_t>(abi.compute_user_sgprs - heaps);
    const std::int32_t res_sgpr = res ? next++ : -1;
    const std::int32_t smp_sgpr = smp ? next++ : -1;
    if (abi.uses_resource_heap) abi.bindless_res_heap_sgpr = res_sgpr;
    if (abi.uses_sampler_heap) abi.bindless_samp_heap_sgpr = smp_sgpr;
    return true;
}

// Emits a loose heap-indexing program under both assumed heap layouts and keeps the one that
// explains more scalar load addresses. Returns false for every other program.
bool EmitWithAssumedHeapBases(const xsx::shader::ParsedShaderContainer& parsed, const xsx::shader::SsaProgram& ssa,
                              xsx::shader::ParsedShaderContainer& bound, xsx::shader::EmittedHlsl& hlsl, bool& both_flags) {
    bool have = false;
    for (const bool both : {false, true}) {
        xsx::shader::ParsedShaderContainer candidate = parsed;
        if (!AssumeFspxHeapBases(candidate, both)) return have;
        auto emitted = xsx::shader::EmitHlslFromSsa(candidate, ssa, 6u);
        if (!have || emitted.untracked_address_load_pcs.size() < hlsl.untracked_address_load_pcs.size()) {
            bound = std::move(candidate);
            hlsl = std::move(emitted);
            both_flags = both;
            have = true;
        }
    }
    return have;
}

// Disassembly in the audit's view: loose heap-indexing programs get the assumed heap bases, and
// every scalar load through an untracked address is marked.
xsx::shader::ShaderStage StageFromCorpusName(const std::filesystem::path& p) {
    using xsx::shader::ShaderStage;
    const std::string stem = p.stem().string();
    const auto pos = stem.rfind('_');
    const std::string suffix = pos == std::string::npos ? std::string() : stem.substr(pos + 1u);
    if (suffix == "ps") return ShaderStage::Pixel;
    if (suffix == "vs") return ShaderStage::Vertex;
    if (suffix == "cs") return ShaderStage::Compute;
    if (suffix == "ms") return ShaderStage::Mesh;
    if (suffix == "as") return ShaderStage::Amplification;
    if (suffix == "gs") return ShaderStage::Geometry;
    if (suffix == "hs") return ShaderStage::Hull;
    if (suffix == "ds") return ShaderStage::Domain;
    return ShaderStage::Unknown;
}

// The runtime names a translation by its stage-1 cache key (DRED "shd=", cache file names). The
// key depends on the root layout, so every blob is keyed with each layout recorded beside it.
int FindCacheKey(std::string prefix, const std::vector<std::filesystem::path>& corpus_dirs) {
    for (auto& ch : prefix) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    xsx::shader::ShaderRecompiler rec;
    rec.Initialize("", 6u);
    std::uint64_t blobs = 0, keys = 0, matches = 0;
    for (const auto& dir : corpus_dirs) {
        std::error_code ec;
        for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
            if (!ent.is_regular_file(ec) || ent.path().extension() != ".dxbc") continue;
            std::ifstream in(ent.path(), std::ios::binary);
            const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (bytes.empty()) continue;
            ++blobs;
            std::uint32_t rejected = 0;
            const auto layouts = xsx::shader::LoadCorpusLayouts(ent.path(), rejected);
            const auto stage = StageFromCorpusName(ent.path());
            for (std::size_t i = 0; i <= layouts.size(); ++i) {
                const xsx::shader::PipelineRootLayout* layout = i == 0 ? nullptr : &layouts[i - 1];
                xsx::shader::QuickShaderMetadata meta{};
                if (!rec.ExtractQuickMetadata(bytes.data(), bytes.size(), stage, meta, layout)) continue;
                ++keys;
                if (meta.cache_key_hex.compare(0, prefix.size(), prefix) != 0) continue;
                ++matches;
                std::printf("%s key=%s layout=%s\n", ent.path().filename().string().c_str(), meta.cache_key_hex.c_str(),
                            layout ? xsx::shader::FormatCorpusLayoutLine(*layout).c_str() : "-");
            }
        }
    }
    std::printf("[INFO] %llu blobs, %llu keys, %llu matches for '%s'\n", static_cast<unsigned long long>(blobs),
                static_cast<unsigned long long>(keys), static_cast<unsigned long long>(matches), prefix.c_str());
    return matches ? 0 : 1;
}

// PKT-51 (DEC-229): proves on the real shaders of the corpus that the analyses at pipeline creation give the same
// results with one shared parse and decoding (PreparedGuest) as with their own parse each. For every blob and every
// root layout recorded beside it, it compares field by field: the quick metadata, the warm lookup (with a cache
// directory), the root pointer uses (decoded with is_wave32 || root_abi.is_wave32), the resource access (decoded with
// is_wave32, also for FSPX analysed as FSSM as SetResourceAccess does) and the memory write classification.
namespace prepared_check {
using namespace xsx::shader;

bool SameSignature(const std::vector<SignatureElement>& a, const std::vector<SignatureElement>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const SignatureElement& x, const SignatureElement& y) {
        return x.semantic_name == y.semantic_name && x.semantic_index == y.semantic_index &&
               x.system_value == y.system_value && x.component_type == y.component_type &&
               x.register_index == y.register_index && x.mask == y.mask && x.rw_mask == y.rw_mask &&
               x.interp_mode == y.interp_mode && x.stream == y.stream && x.packed_half_varying == y.packed_half_varying;
    });
}

bool SameFixedTables(const FixedTableAccess& a, const FixedTableAccess& b) {
    return a.proven == b.proven && a.submit_only_proof == b.submit_only_proof &&
           std::equal(a.tables.begin(), a.tables.end(), b.tables.begin(), b.tables.end(),
                      [](const auto& x, const auto& y) { return x.low_mask == y.low_mask && x.limit == y.limit; });
}

bool SameAccess(const StageResourceAccess& a, const StageResourceAccess& b) {
    return a.images == b.images && SameFixedTables(a.fixed_tables, b.fixed_tables);
}

bool SameMeta(const QuickShaderMetadata& a, const QuickShaderMetadata& b) {
    return a.valid == b.valid && a.stage == b.stage && a.embedded_rts0 == b.embedded_rts0 &&
           SameSignature(a.output_signature, b.output_signature) && a.bounded_resource_tables == b.bounded_resource_tables &&
           a.may_access_textures == b.may_access_textures && a.table_slots == b.table_slots &&
           a.root_pointer_uses == b.root_pointer_uses && a.debug_entry_name == b.debug_entry_name &&
           a.cache_key_hex == b.cache_key_hex && a.ps_flat_input_reg_mask == b.ps_flat_input_reg_mask;
}

bool SameWarm(const RecompileResult& a, const RecompileResult& b) {
    return a.success == b.success && a.from_cache == b.from_cache && a.passthrough_native == b.passthrough_native &&
           a.source_kind == b.source_kind && a.stage == b.stage && a.decoded_inst_count == b.decoded_inst_count &&
           a.dropped_inst_count == b.dropped_inst_count && a.dxil_bytecode == b.dxil_bytecode &&
           a.embedded_rts0 == b.embedded_rts0 && SameSignature(a.output_signature, b.output_signature) &&
           a.bounded_resource_tables == b.bounded_resource_tables && a.may_access_textures == b.may_access_textures &&
           a.table_slots == b.table_slots && a.root_pointer_uses == b.root_pointer_uses &&
           a.debug_entry_name == b.debug_entry_name && a.cache_key_hex == b.cache_key_hex &&
           a.ps_flat_input_reg_mask == b.ps_flat_input_reg_mask && a.diagnostic == b.diagnostic &&
           a.used_signature_fallback == b.used_signature_fallback && a.dropped_mnemonics == b.dropped_mnemonics;
}

struct Totals {
    std::atomic<std::uint64_t> blobs{0}, parsed{0}, with_code{0}, wave_differs{0}, metas{0}, warm_hits{0},
        rpu{0}, access{0}, fspx_access{0}, writes{0}, mismatches{0};
};

void CheckBlob(const std::filesystem::path& path, const std::filesystem::path& cache_dir, Totals& t) {
    std::ifstream in(path, std::ios::binary);
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.empty()) return;
    t.blobs.fetch_add(1u);
    const auto stage = StageFromCorpusName(path);
    const auto guest = PreparedGuest::Parse(bytes.data(), bytes.size(), stage);
    auto mismatch = [&](const char* what) {
        t.mismatches.fetch_add(1u);
        std::printf("[MISMATCH] %s: %s\n", path.filename().string().c_str(), what);
    };
    // The old path parses on its own; the parse itself must agree.
    ParsedShaderContainer own;
    const bool own_ok = ParseShaderContainer(bytes.data(), bytes.size(), stage, own);
    if (own_ok != guest.parsed_ok) mismatch("parse result");
    if (guest.parsed_ok) {
        t.parsed.fetch_add(1u);
        const auto& p = guest.parsed;
        if (!p.rdna2_words.empty()) t.with_code.fetch_add(1u);
        if ((p.is_wave32 || p.root_abi.is_wave32) != p.is_wave32) t.wave_differs.fetch_add(1u);
        // Root pointer uses: own decoding with the root ABI wave width versus the shared one when it matches.
        // Old side on the independent parse `own`, new side on the shared parse and decoding (Hydrogen's review).
        if (AnalyzeRootPointerUses(own) != AnalyzeRootPointerUses(p, guest.CodeFor(p.is_wave32 || p.root_abi.is_wave32)))
            mismatch("root pointer uses");
        t.rpu.fetch_add(1u);
        if (!SameAccess(AnalyzeStageResourceAccess(own), AnalyzeStageResourceAccess(p, guest.CodeFor(p.is_wave32))))
            mismatch("resource access");
        t.access.fetch_add(1u);
        if (p.kind == ContainerKind::ScarlettAcccFspx) {
            auto old_like = own;
            old_like.kind = ContainerKind::ScarlettXdatFssm;
            auto fssm_like = p;
            fssm_like.kind = ContainerKind::ScarlettXdatFssm;
            if (!SameAccess(AnalyzeStageResourceAccess(old_like),
                            AnalyzeStageResourceAccess(fssm_like, guest.CodeFor(fssm_like.is_wave32))))
                mismatch("resource access (FSPX as FSSM)");
            t.fspx_access.fetch_add(1u);
        }
    }
    const auto old_writes = ClassifyGuestMemoryWrites(bytes.data(), bytes.size(), stage);
    const auto new_writes = (!guest.parsed_ok || guest.parsed.rdna2_words.empty()) ? GuestMemoryWrites::unknown
                                                                                     : ClassifyGuestMemoryWrites(guest.code);
    if (old_writes != new_writes) mismatch("memory writes");
    t.writes.fetch_add(1u);

    std::uint32_t rejected = 0;
    const auto layouts = LoadCorpusLayouts(path, rejected);
    for (std::size_t i = 0; i <= layouts.size(); ++i) {
        const PipelineRootLayout* layout = i == 0 ? nullptr : &layouts[i - 1];
        // Fresh recompilers per lookup: a RAM cache entry from the first call would answer the second.
        ShaderRecompiler old_rec, new_rec;
        old_rec.Initialize(cache_dir, 6u);
        new_rec.Initialize(cache_dir, 6u);
        old_rec.Cache().SetMemoryLayerEnabled(false);
        new_rec.Cache().SetMemoryLayerEnabled(false);
        QuickShaderMetadata a{}, b{};
        const bool ok_a = old_rec.ExtractQuickMetadata(bytes.data(), bytes.size(), stage, a, layout);
        const bool ok_b = new_rec.ExtractQuickMetadata(bytes.data(), bytes.size(), stage, b, layout, &guest);
        if (ok_a != ok_b || (ok_a && !SameMeta(a, b))) mismatch("quick metadata");
        t.metas.fetch_add(1u);
        if (cache_dir.empty()) continue;
        RecompileResult wa{}, wb{};
        const bool hit_a = old_rec.TryLookupWarm(bytes.data(), bytes.size(), stage, wa, layout);
        const bool hit_b = new_rec.TryLookupWarm(bytes.data(), bytes.size(), stage, wb, layout, &guest);
        if (hit_a != hit_b || (hit_a && !SameWarm(wa, wb))) mismatch("warm lookup");
        if (hit_a) t.warm_hits.fetch_add(1u);
    }
}

int Run(const std::vector<std::filesystem::path>& corpus_dirs, const std::filesystem::path& cache_dir) {
    std::vector<std::filesystem::path> files;
    for (const auto& dir : corpus_dirs) {
        std::error_code ec;
        for (const auto& ent : std::filesystem::directory_iterator(dir, ec))
            if (ent.is_regular_file(ec) && ent.path().extension() == ".dxbc") files.push_back(ent.path());
    }
    Totals t;
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> workers;
    const unsigned n = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
    for (unsigned w = 0; w < n; ++w) {
        workers.emplace_back([&] {
            for (std::size_t i; (i = next.fetch_add(1u)) < files.size();) CheckBlob(files[i], cache_dir, t);
        });
    }
    for (auto& w : workers) w.join();
    std::printf("[INFO] blobs %llu, parsed %llu, with RDNA2 code %llu, root ABI wave width differs %llu\n"
                "[INFO] compared: quick metadata %llu, warm lookups with hit %llu, root pointer uses %llu, "
                "resource access %llu (+%llu FSPX as FSSM), memory writes %llu\n[INFO] mismatches: %llu\n",
                static_cast<unsigned long long>(t.blobs.load()), static_cast<unsigned long long>(t.parsed.load()),
                static_cast<unsigned long long>(t.with_code.load()), static_cast<unsigned long long>(t.wave_differs.load()),
                static_cast<unsigned long long>(t.metas.load()), static_cast<unsigned long long>(t.warm_hits.load()),
                static_cast<unsigned long long>(t.rpu.load()), static_cast<unsigned long long>(t.access.load()),
                static_cast<unsigned long long>(t.fspx_access.load()), static_cast<unsigned long long>(t.writes.load()),
                static_cast<unsigned long long>(t.mismatches.load()));
    return t.mismatches.load() == 0u ? 0 : 1;
}
}  // namespace prepared_check

int DumpIsa(const std::string& path) {
    using namespace xsx::shader;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::fprintf(stderr, "[ERR] Cannot open '%s'\n", path.c_str());
        return 1;
    }
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    ParsedShaderContainer parsed{};
    if (!ParseShaderContainer(bytes.data(), bytes.size(), ShaderStage::Unknown, parsed)) {
        std::fprintf(stderr, "[ERR] Cannot parse '%s'\n", path.c_str());
        return 1;
    }
    const bool wave32 = parsed.is_wave32 || parsed.root_abi.is_wave32;
    const ShaderStage stage = parsed.stage != ShaderStage::Unknown ? parsed.stage : ShaderStage::Compute;
    const auto insts = DecodeRdna2Program(parsed.rdna2_words, wave32);
    const auto ssa = BuildSsaProgram(stage, insts);
    ParsedShaderContainer bound{};
    EmittedHlsl hlsl{};
    bool both_flags = false;
    const bool assumed = EmitWithAssumedHeapBases(parsed, ssa, bound, hlsl, both_flags);
    if (!assumed) hlsl = EmitHlslFromSsa(parsed, ssa, 6u);
    const auto& abi = assumed ? bound.root_abi : parsed.root_abi;
    std::printf("// user_sgprs=%u res_heap_s=%d samp_heap_s=%d%s\n", abi.compute_user_sgprs, abi.bindless_res_heap_sgpr,
                abi.bindless_samp_heap_sgpr,
                assumed ? (both_flags ? " (assumed: both heap flags set)" : " (assumed: heap flags = heap use)") : "");
    for (const auto& rt : abi.root_tables)
        std::printf("//   RootTable param=%u sgpr=s%u is_samp=%d\n", rt.root_param_index, rt.table_ptr_sgpr, rt.is_sampler_table ? 1 : 0);
    for (const auto& rc : abi.root_constants)
        std::printf("//   RootConst param=%u sgpr=s%u n=%u\n", rc.root_param_index, rc.start_sgpr, rc.num_dwords);
    for (const auto& rd : abi.root_descriptors)
        std::printf("//   RootDesc kind=%u param=%u sgpr=s%u\n", static_cast<unsigned>(rd.kind), rd.root_param_index, rd.start_sgpr);
    const auto& marks = hlsl.untracked_address_load_pcs;
    std::printf("// untracked scalar address loads=%zu\n", marks.size());
    for (const auto& ins : insts) {
        const bool mark = std::binary_search(marks.begin(), marks.end(), ins.pc_dword);
        std::printf("%6u: %s%s\n", ins.pc_dword, FormatRdna2Disassembly(ins, wave32).c_str(), mark ? "   ; <- untracked address" : "");
    }
    return 0;
}

void AuditBlob(const std::vector<std::uint8_t>& bytes, xsx::shader::ShaderStage hint, const std::string& label, AbiAudit& a) {
    using namespace xsx::shader;
    ++a.blobs;
    ParsedShaderContainer parsed{};
    if (!ParseShaderContainer(bytes.data(), bytes.size(), hint, parsed)) {
        ++a.parse_failures;
        return;
    }
    const auto& abi = parsed.root_abi;
    if (parsed.kind == ContainerKind::ScarlettXdatFssm && abi.compute_pgm_rsrc2 != 0u && abi.lds_byte_size != 0u) {
        const int w = (parsed.is_wave32 || abi.is_wave32) ? 1 : 0;
        const std::uint32_t blocks = (abi.compute_pgm_rsrc2 >> 15) & 0x1FFu;
        ++a.lds_rsrc_pairs[w];
        if (blocks == (abi.lds_byte_size + 255u) / 256u) ++a.lds_match_256[w];
        if (blocks == (abi.lds_byte_size + 511u) / 512u) ++a.lds_match_512[w];
    }
    if (parsed.kind == ContainerKind::ScarlettAcccFspx && ((abi.compute_pgm_rsrc2 >> 15) & 0x1FFu) != 0u) {
        if (parsed.is_wave32 || abi.is_wave32) ++a.fspx_lds_w32; else ++a.fspx_lds_w64;
    }
    if (parsed.kind == ContainerKind::ScarlettAcccFspx) {
        ++a.fspx;
        if (abi.has_meta_section) ++a.fspx_root_map;
    }
    for (const auto& tb : abi.table_bindings) {
        ++a.table_bindings;
        if (tb.psv_res_kind == 0u) ++a.table_bindings_without_psv;
    }
    const ShaderStage stage = parsed.stage != ShaderStage::Unknown ? parsed.stage : (hint != ShaderStage::Unknown ? hint : ShaderStage::Compute);
    const auto insts = DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32);
    const auto ssa = BuildSsaProgram(stage, insts);
    {
        const bool wave32 = parsed.is_wave32 || abi.is_wave32;
        int group = -1;
        if (stage == ShaderStage::Compute) {
            const auto w = ClassifyWave64Dependency(parsed, ssa);
            const std::uint32_t threads = w.orig_threads[0] * w.orig_threads[1] * w.orig_threads[2];
            if (w.dep_class != Wave64DependencyClass::RequiresDualWarpBridge) group = (!wave32 && threads > 32u) ? 0 : 1;
        } else {
            group = wave32 ? 3 : 2;
        }
        if (group >= 0) {
            const auto mu = AnalyzeLaneMaskUses(ssa);
            ++a.mask_group_total[group];
            if (mu.Any()) ++a.mask_group_any[group];
            const std::uint32_t reasons[5] = {mu.scalar_mask_arithmetic, mu.vector_mask_data_reads, mu.vcc_branches,
                                              mu.mask_scc_branches, mu.exec_branches_over_scalar};
            for (int r = 0; r < 5; ++r) if (reasons[r]) ++a.mask_reason[group][r];
        }
    }
    if (stage == ShaderStage::Compute) {
        ++a.compute;
        const auto w64 = ClassifyWave64Dependency(parsed, ssa);
        if (w64.dep_class == Wave64DependencyClass::RequiresDualWarpBridge) ++a.class_c;
        else if (w64.dep_class == Wave64DependencyClass::SubWarp32Native) ++a.class_b;
        else ++a.class_a;
        if (w64.reason_flags & kW64ReasonReadLaneUpperOrDyn) ++a.reason_readfirstlane_or_lane;
        if (w64.reason_flags & kW64ReasonBarrierHalfDivergence) ++a.reason_barrier_half_divergence;
        if (w64.inject_lds_raw_barriers) ++a.lds_raw_barriers;
    }
    {
        bool barrier = false, global_writes = false, glc = false;
        for (const auto& ins : insts) {
            if (ins.encoding == InstEncoding::Sopp && ins.opcode == 10u) barrier = true;
            const bool vmem = ins.encoding == InstEncoding::Mubuf || ins.encoding == InstEncoding::Mtbuf ||
                              ins.encoding == InstEncoding::Mimg || ins.encoding == InstEncoding::Global ||
                              ins.encoding == InstEncoding::Flat;
            if (!vmem) continue;
            const bool atomic = ins.mnemonic.find("atomic") != std::string::npos;
            if (atomic || ins.mnemonic.find("store") != std::string::npos) global_writes = true;
            if (ins.mem_glc && !atomic) glc = true;
        }
        if (barrier && global_writes && stage == ShaderStage::Compute) ++a.compute_barrier_global_writes;
        if (barrier && global_writes && stage == ShaderStage::Mesh) {
            ++a.mesh_barrier_global_writes;
            if (!ssa.uses_lds) ++a.mesh_barrier_global_writes_no_lds;
        }
        if (glc) ++(stage == ShaderStage::Compute ? a.glc_shaders_compute : a.glc_shaders_graphics);
    }
    const auto hlsl = EmitHlslFromSsa(parsed, ssa, 6u);
    a.dropped_instructions += hlsl.dropped_instructions;
    if (hlsl.dropped_mnemonics.contains("<control-flow>") ||
        hlsl.first_drop_reason.find("uniform control-flow analysis") != std::string::npos) {
        ++a.emitter_structural_failures;
        if (a.samples.size() < 24u) a.samples.push_back(label + ": " + hlsl.first_drop_reason);
    }
    // A descriptor read through a root-table SGPR must start at the bound table base.
    if (abi.has_fssm_abi && !abi.has_spilled_user_data) {
        for (const auto& ins : insts) {
            if (ins.encoding != InstEncoding::Smem || !ins.mnemonic.starts_with("s_load_dword")) continue;
            const auto* table = abi.FindRootTableBySgpr(ins.mem_srsrc);
            if (!table || table->is_sampler_table) continue;
            ++a.table_sgpr_reads;
            const std::string seed = "s" + std::to_string(table->table_ptr_sgpr) + " = _xsx_tbl_" +
                                     std::to_string(table->root_param_index) + ";";
            if (hlsl.source.find(seed) == std::string::npos) {
                ++a.table_base_missing;
                if (a.samples.size() < 24u) a.samples.push_back(label + ": table SGPR s" + std::to_string(ins.mem_srsrc) +
                                                                " read without base " + seed);
            }
            break;
        }
    }
    // A loose heap-indexing program must explain every scalar load address once its heap bases are known.
    ParsedShaderContainer bound{};
    EmittedHlsl heap_hlsl{};
    bool both_flags = false;
    const bool heap_user = EmitWithAssumedHeapBases(parsed, ssa, bound, heap_hlsl, both_flags);
    if (heap_user) {
        ++a.fspx_heap_users;
        if (!hlsl.untracked_address_load_pcs.empty()) ++a.fspx_heap_untracked_unbound;
        if (!heap_hlsl.untracked_address_load_pcs.empty()) {
            ++a.fspx_heap_untracked_programs;
            a.fspx_heap_untracked_loads += heap_hlsl.untracked_address_load_pcs.size();
        }
    }
    // Every program as the runtime binds it (loose heap users with their heap bases).
    const auto& effective = heap_user ? heap_hlsl : hlsl;
    if (!effective.untracked_address_load_pcs.empty()) {
        ++a.untracked_programs;
        a.untracked_loads += effective.untracked_address_load_pcs.size();
        if (ssa.uses_bvh_op) ++a.untracked_bvh_programs;
        if (a.samples.size() < 24u)
            a.samples.push_back(label + ": " + std::to_string(effective.untracked_address_load_pcs.size()) +
                                " scalar loads through an untracked address" + (ssa.uses_bvh_op ? " (ray tracing)" : ""));
    }
}

int RunAbiAudit(const std::vector<std::filesystem::path>& dirs, const std::vector<std::filesystem::path>& pes) {
    std::vector<std::filesystem::path> files;
    for (const auto& dir : dirs) {
        std::error_code ec;
        for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
            if (ent.is_regular_file(ec) && ent.path().extension() == ".dxbc") files.push_back(ent.path());
        }
    }
    std::sort(files.begin(), files.end());
    std::atomic<std::size_t> next{0};
    const unsigned n_workers = (std::max)(1u, (std::min)(16u, std::thread::hardware_concurrency()));
    std::vector<AbiAudit> partial(n_workers);
    std::vector<std::thread> workers;
    for (unsigned w = 0; w < n_workers; ++w) {
        workers.emplace_back([&, w] {
            for (std::size_t i = next.fetch_add(1); i < files.size(); i = next.fetch_add(1)) {
                std::ifstream in(files[i], std::ios::binary);
                const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                const std::string stem = files[i].stem().string();
                auto hint = xsx::shader::ShaderStage::Unknown;
                if (stem.ends_with("_cs")) hint = xsx::shader::ShaderStage::Compute;
                else if (stem.ends_with("_ps")) hint = xsx::shader::ShaderStage::Pixel;
                else if (stem.ends_with("_vs")) hint = xsx::shader::ShaderStage::Vertex;
                else if (stem.ends_with("_ms")) hint = xsx::shader::ShaderStage::Mesh;
                AuditBlob(bytes, hint, files[i].filename().string(), partial[w]);
            }
        });
    }
    for (auto& t : workers) t.join();
    AbiAudit total;
    for (const auto& p : partial) total.Merge(p);
    if (!pes.empty()) {
        std::fprintf(stderr, "[WARN] --abi-audit covers corpus directories only; --scan-pe is ignored here\n");
    }
    std::printf("=== ABI audit ===\n"
                "blobs=%llu parse_failures=%llu\n"
                "loose FSPX=%llu with complete section 7 root map=%llu\n"
                "compute=%llu class A=%llu B=%llu C=%llu | C because of lane reads=%llu, barrier with half-divergent branch=%llu | injected LDS barriers=%llu\n"
                "table bindings=%llu without PSV match=%llu\n"
                "shaders reading descriptors through a root-table SGPR=%llu without table base=%llu\n"
                "emitter structural failures=%llu dropped instructions=%llu\n",
                static_cast<unsigned long long>(total.blobs), static_cast<unsigned long long>(total.parse_failures),
                static_cast<unsigned long long>(total.fspx), static_cast<unsigned long long>(total.fspx_root_map),
                static_cast<unsigned long long>(total.compute), static_cast<unsigned long long>(total.class_a),
                static_cast<unsigned long long>(total.class_b), static_cast<unsigned long long>(total.class_c),
                static_cast<unsigned long long>(total.reason_readfirstlane_or_lane),
                static_cast<unsigned long long>(total.reason_barrier_half_divergence),
                static_cast<unsigned long long>(total.lds_raw_barriers),
                static_cast<unsigned long long>(total.table_bindings), static_cast<unsigned long long>(total.table_bindings_without_psv),
                static_cast<unsigned long long>(total.table_sgpr_reads), static_cast<unsigned long long>(total.table_base_missing),
                static_cast<unsigned long long>(total.emitter_structural_failures),
                static_cast<unsigned long long>(total.dropped_instructions));
    for (int w = 0; w < 2; ++w) {
        std::printf("FSSM compute %s: LDS bytes with RSRC2 pairs=%llu, LDS_SIZE matches 256-byte blocks=%llu, 512-byte blocks=%llu\n",
                    w ? "wave32" : "wave64", static_cast<unsigned long long>(total.lds_rsrc_pairs[w]),
                    static_cast<unsigned long long>(total.lds_match_256[w]), static_cast<unsigned long long>(total.lds_match_512[w]));
    }
    static const char* kGroups[4] = {"compute split wave64 (A/B)", "compute wave32 or one half", "graphics wave64", "graphics wave32"};
    for (int g = 0; g < 4; ++g) {
        std::printf("lane masks %-28s shaders=%llu affected=%llu | scalar mask math=%llu vector mask data=%llu vcc branch=%llu mask SCC branch=%llu exec branch over scalar=%llu\n",
                    kGroups[g], static_cast<unsigned long long>(total.mask_group_total[g]),
                    static_cast<unsigned long long>(total.mask_group_any[g]),
                    static_cast<unsigned long long>(total.mask_reason[g][0]), static_cast<unsigned long long>(total.mask_reason[g][1]),
                    static_cast<unsigned long long>(total.mask_reason[g][2]), static_cast<unsigned long long>(total.mask_reason[g][3]),
                    static_cast<unsigned long long>(total.mask_reason[g][4]));
    }
    std::printf("loose FSPX with LDS: wave32=%llu wave64=%llu\n", static_cast<unsigned long long>(total.fspx_lds_w32),
                static_cast<unsigned long long>(total.fspx_lds_w64));
    std::printf("memory model: s_barrier with global writes compute=%llu mesh=%llu (mesh without LDS=%llu) | "
                "shaders with coherent (GLC) non-atomic accesses compute=%llu graphics=%llu\n",
                static_cast<unsigned long long>(total.compute_barrier_global_writes),
                static_cast<unsigned long long>(total.mesh_barrier_global_writes),
                static_cast<unsigned long long>(total.mesh_barrier_global_writes_no_lds),
                static_cast<unsigned long long>(total.glc_shaders_compute),
                static_cast<unsigned long long>(total.glc_shaders_graphics));
    std::printf("scalar loads through an untracked address: programs=%llu (with ray tracing=%llu) loads=%llu | loose FSPX "
                "indexing the heaps directly=%llu, untracked without heap bases=%llu, with heap bases: programs=%llu loads=%llu\n",
                static_cast<unsigned long long>(total.untracked_programs),
                static_cast<unsigned long long>(total.untracked_bvh_programs),
                static_cast<unsigned long long>(total.untracked_loads),
                static_cast<unsigned long long>(total.fspx_heap_users),
                static_cast<unsigned long long>(total.fspx_heap_untracked_unbound),
                static_cast<unsigned long long>(total.fspx_heap_untracked_programs),
                static_cast<unsigned long long>(total.fspx_heap_untracked_loads));
    for (const auto& s : total.samples) std::printf("  %s\n", s.c_str());
    return (total.parse_failures || total.table_base_missing || total.emitter_structural_failures) ? 5 : 0;
}
} // namespace

int main(int argc, char** argv) {
    std::vector<std::filesystem::path> corpus_dirs;
    std::vector<std::filesystem::path> pe_files;
    std::filesystem::path cache_dir;
    std::filesystem::path out_report_path;
    std::filesystem::path llvm_mc_path;
    std::filesystem::path prepare_pixel_path;
    std::string dump_hlsl_target;
    std::string dump_isa_target;
    std::string find_key_prefix;
    int layout_index = 0;  // --dump-hlsl: 0 = no layout, n = n-th layout recorded beside the blob
    bool enable_recompile = true;
    bool emit_only = false;
    bool recompile_explicit = false;
    bool strict_mode = false;
    bool abi_audit = false;
    bool check_prepared = false;  // PKT-51: --check-prepared

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--corpus-dir" && i + 1 < argc) {
            corpus_dirs.emplace_back(argv[++i]);
        } else if (arg == "--scan-pe" && i + 1 < argc) {
            pe_files.emplace_back(argv[++i]);
        } else if (arg == "--prepare-native-pixel") {
            if (i + 1 >= argc) return 2;
            prepare_pixel_path = argv[++i];
        } else if (arg == "--cache-dir" && i + 1 < argc) {
            cache_dir = argv[++i];
        } else if (arg == "--out" && i + 1 < argc) {
            out_report_path = argv[++i];
        } else if (arg == "--llvm-diff" && i + 1 < argc) {
            llvm_mc_path = argv[++i];
        } else if (arg == "--dump-hlsl" && i + 1 < argc) {
            dump_hlsl_target = argv[++i];
        } else if (arg == "--dump-isa" && i + 1 < argc) {
            dump_isa_target = argv[++i];
        } else if (arg == "--find-cache-key" && i + 1 < argc) {
            find_key_prefix = argv[++i];
        } else if (arg == "--layout-index" && i + 1 < argc) {
            layout_index = std::atoi(argv[++i]);
        } else if (arg == "--no-recompile") {
            enable_recompile = false;
            recompile_explicit = true;
        } else if (arg == "--emit-only") {
            emit_only = true;
            enable_recompile = false;
            recompile_explicit = true;
        } else if (arg == "--recompile") {
            enable_recompile = true;
            recompile_explicit = true;
        } else if (arg == "--strict") {
            strict_mode = true;
        } else if (arg == "--abi-audit") {
            abi_audit = true;
        } else if (arg == "--check-prepared") {
            check_prepared = true;
        } else if (arg == "--help" || arg == "-h") {
            std::printf("Usage: xsx_shader_corpus_tool [--corpus-dir <dir>] [--scan-pe <pe>] "
                        "[--cache-dir <dir>] [--no-recompile] [--strict] [--llvm-diff <llvm-mc.exe>] "
                        "[--dump-hlsl <path>] [--dump-isa <path>] [--out <file>] [--abi-audit] [--check-prepared]\n"
                        "       xsx_shader_corpus_tool --prepare-native-pixel <signed.dxil> --cache-dir <dir> [--out <export.dxil>]\n");
            return 0;
        }
    }

    if (!prepare_pixel_path.empty()) return PreparePixel(prepare_pixel_path, cache_dir, out_report_path);
    if (!dump_isa_target.empty()) return DumpIsa(dump_isa_target);
    if (!find_key_prefix.empty()) {
        return FindCacheKey(find_key_prefix, corpus_dirs.empty()
                                                 ? std::vector<std::filesystem::path>{"sandbox/shader_corpus"}
                                                 : corpus_dirs);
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
        std::uint32_t rejected = 0;
        const auto layouts = xsx::shader::LoadCorpusLayouts(dump_hlsl_target, rejected);
        const xsx::shader::PipelineRootLayout* layout = nullptr;
        if (layout_index > 0) {
            if (static_cast<std::size_t>(layout_index) > layouts.size()) {
                std::fprintf(stderr, "[ERR] Layout %d not recorded (%zu layouts)\n", layout_index, layouts.size());
                return 1;
            }
            layout = &layouts[static_cast<std::size_t>(layout_index) - 1u];
            std::printf("// layout %d: %s\n", layout_index, xsx::shader::FormatCorpusLayoutLine(*layout).c_str());
        }
        const auto rr = rec.Recompile(bytes.data(), bytes.size(), StageFromCorpusName(dump_hlsl_target), layout);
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
    if (abi_audit) return RunAbiAudit(corpus_dirs, pe_files);
    if (check_prepared) return prepared_check::Run(corpus_dirs, cache_dir);

    xsx::shader::ShaderRecompiler recompiler;
    if (enable_recompile) {
        recompiler.Initialize(cache_dir, 6u);
        if (strict_mode) {
            recompiler.SetStrictValidation(true);
        }
    }
    xsx::shader::ShaderRecompiler* rec_ptr = enable_recompile ? &recompiler : nullptr;

    xsx::shader::ShaderCorpusReport report{};
    const auto scan_start = std::chrono::steady_clock::now();
    for (const auto& dir : corpus_dirs) {
        const std::size_t n = xsx::shader::ScanCorpusDirectory(dir, rec_ptr, report, emit_only);
        std::printf("[INFO] Scanned corpus dir '%s' -> %zu blobs\n", dir.string().c_str(), n);
    }
    for (const auto& pe : pe_files) {
        const std::size_t n = xsx::shader::ScanEmbeddedDxbcInBinary(pe, rec_ptr, report, emit_only);
        std::printf("[INFO] Scanned PE binary '%s' -> %zu unique embedded DXBC blobs\n", pe.string().c_str(), n);
    }

    std::string formatted = xsx::shader::FormatCorpusReport(report);
    if (enable_recompile) {
        const auto t = recompiler.GetTelemetry();
        const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - scan_start).count();
        char line[320]{};
        std::snprintf(line, sizeof(line),
                      "\n-- Shader Cache --\n  Requests: %llu | stage-1 hits: %llu | HLSL cache hits: %llu | DXC compiles: %llu | failures: %llu | %.1f s\n",
                      static_cast<unsigned long long>(t.total_requests), static_cast<unsigned long long>(t.cache_hits),
                      static_cast<unsigned long long>(t.hlsl_cache_hits), static_cast<unsigned long long>(t.dxc_compiles),
                      static_cast<unsigned long long>(t.failures), seconds);
        formatted += line;
    }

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
                        report.hlsl_switch_stmt_shaders != 0u || report.hlsl_wavesize64_shaders != 0u ||
                        report.layout_variants_failed != 0u || report.layout_records_rejected != 0u)) return 4;
    return 0;
}
