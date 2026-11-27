#include "shims/d3d12_xs/d3d12_descriptor_access.h"

#include <dxcapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <string_view>

namespace xsx::d3d {
namespace {
using Text = std::string_view;
using Microsoft::WRL::ComPtr;

bool Take(Text& text, Text prefix) {
    if (!text.starts_with(prefix)) return false;
    text.remove_prefix(prefix.size());
    return true;
}
bool Number(Text& text, UINT& value) {
    auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
    if (parsed.ec != std::errc{}) return false;
    text.remove_prefix(static_cast<std::size_t>(parsed.ptr - text.data()));
    return true;
}
bool Operand(Text& text, UINT& id) { return Take(text, "%") && Number(text, id); }

enum class ValueKind { TableCBuffer, TableRow, TableIndex };
struct Value { ValueKind kind; UINT index{}, offset{}; };

bool HasOnlySafeModuleGlobals(Text line) {
    constexpr Text kGroupSharedPrefix = "addrspace(3)* @";
    constexpr Text kNoopGlobal = "@dx.nothing.a";
    for (std::size_t at = line.find('@'); at != Text::npos;) {
        const bool is_lds = at + 1 >= kGroupSharedPrefix.size() &&
                            line.substr(at + 1 - kGroupSharedPrefix.size(), kGroupSharedPrefix.size()) == kGroupSharedPrefix;
        const bool is_noop = line.substr(at).starts_with(kNoopGlobal);
        if (!is_lds && !is_noop) return false;
        if (at + 1 < line.size() && line[at + 1] == '"') {
            const auto end_quote = line.find('"', at + 2);
            if (end_quote == Text::npos) return false;
            at = line.find('@', end_quote + 1);
        } else {
            at = line.find('@', at + 1);
        }
    }
    return true;
}

struct HeapIndexToken {
    bool is_ssa = false;
    UINT value = 0; // SSA %id if is_ssa, else immediate UINT
};

bool ParseHeapIndexToken(Text& line, HeapIndexToken& out) {
    UINT v{};
    if (Operand(line, v)) {
        out = {true, v};
        return true;
    }
    if (Number(line, v)) {
        out = {false, v};
        return true;
    }
    return false;
}

struct ResolvedHeapIndex {
    std::vector<DescriptorAccess> static_slots;
    bool has_zero_imm = false;
    bool all_bounded = true;
    bool has_unbounded = false;
};

bool ParsePhiArms(Text rhs, std::vector<HeapIndexToken>& arms) {
    if (!Take(rhs, "phi i32 ")) return false;
    while (!rhs.empty()) {
        while (rhs.starts_with(" ")) rhs.remove_prefix(1);
        if (!Take(rhs, "[")) return false;
        while (rhs.starts_with(" ")) rhs.remove_prefix(1);
        HeapIndexToken tok{};
        if (rhs.starts_with("-")) {
            // Negative immediates (e.g. -1) are unbounded non-zero constants.
            const auto comma = rhs.find(',');
            if (comma == Text::npos) return false;
            tok = {false, UINT_MAX};
            rhs.remove_prefix(comma);
        } else if (!ParseHeapIndexToken(rhs, tok)) {
            return false;
        }
        const auto close = rhs.find(']');
        if (close == Text::npos) return false;
        arms.push_back(tok);
        rhs.remove_prefix(close + 1);
        while (rhs.starts_with(" ")) rhs.remove_prefix(1);
        if (rhs.empty()) break;
        if (!Take(rhs, ",")) return false;
    }
    return !arms.empty();
}

ResolvedHeapIndex ResolveHeapIndex(const HeapIndexToken& root,
                                   const std::map<UINT, Value>& known,
                                   const std::map<UINT, Text>& defs,
                                   bool allow_compute_dynamic) {
    ResolvedHeapIndex res;
    std::vector<HeapIndexToken> stack{root};
    std::set<UINT> visited;
    constexpr UINT kMaxBoundedDescriptorMask = 0x7ffffffu;

    while (!stack.empty()) {
        const auto tok = stack.back();
        stack.pop_back();
        if (!tok.is_ssa) {
            if (tok.value == 0) {
                res.has_zero_imm = true;
            } else if (tok.value > kMaxBoundedDescriptorMask) {
                res.all_bounded = false;
                res.has_unbounded = true;
            }
            continue;
        }
        if (!visited.insert(tok.value).second) continue;

        const auto kv = known.find(tok.value);
        if (kv != known.end() && kv->second.kind == ValueKind::TableIndex) {
            const DescriptorAccess acc{kv->second.index, kv->second.offset};
            if (std::find(res.static_slots.begin(), res.static_slots.end(), acc) == res.static_slots.end())
                res.static_slots.push_back(acc);
            continue;
        }
        if (!allow_compute_dynamic) {
            res.all_bounded = false;
            res.has_unbounded = true;
            continue;
        }
        const auto def_it = defs.find(tok.value);
        if (def_it == defs.end()) {
            res.all_bounded = false;
            res.has_unbounded = true;
            continue;
        }
        Text rhs = def_it->second;
        if (Take(rhs, "add ")) {
            Take(rhs, "nuw ");
            Take(rhs, "nsw ");
            UINT zero_imm{}, forwarded{};
            if (Take(rhs, "i32 ") && Number(rhs, zero_imm) && zero_imm == 0 &&
                Take(rhs, ", ") && Operand(rhs, forwarded) && rhs.empty()) {
                stack.push_back({true, forwarded});
                continue;
            }
            res.all_bounded = false;
            res.has_unbounded = true;
            continue;
        }
        if (Take(rhs, "and i32 ")) {
            UINT s_op{}, mask{};
            Text copy = rhs;
            const bool lhs_op = Operand(rhs, s_op) && Take(rhs, ", ") && Number(rhs, mask) && rhs.empty();
            const bool rhs_op = !lhs_op && Number(copy, mask) && Take(copy, ", ") && Operand(copy, s_op) && copy.empty();
            if ((lhs_op || rhs_op) && mask > 0u && mask <= kMaxBoundedDescriptorMask) {
                continue;
            }
            res.all_bounded = false;
            res.has_unbounded = true;
            continue;
        }
        if (Take(rhs, "lshr ")) {
            Take(rhs, "exact ");
            UINT s_op{}, shift{};
            if (Take(rhs, "i32 ") && Operand(rhs, s_op) && Take(rhs, ", ") &&
                Number(rhs, shift) && rhs.empty() && shift >= 5u && shift < 32u) {
                continue;
            }
            res.all_bounded = false;
            res.has_unbounded = true;
            continue;
        }
        std::vector<HeapIndexToken> arms;
        if (ParsePhiArms(def_it->second, arms)) {
            stack.insert(stack.end(), arms.begin(), arms.end());
            continue;
        }
        res.all_bounded = false;
        res.has_unbounded = true;
    }
    return res;
}

bool IsControlFlowPhiIndex(const HeapIndexToken& tok, const std::map<UINT, Text>& defs) {
    if (!tok.is_ssa) return false;
    const auto it = defs.find(tok.value);
    if (it == defs.end()) return false;
    Text rhs = it->second;
    if (rhs.starts_with("phi i32 ")) return true;
    if (Take(rhs, "add ")) {
        Take(rhs, "nuw ");
        Take(rhs, "nsw ");
        UINT zero_imm{}, src{};
        if (Take(rhs, "i32 ") && Number(rhs, zero_imm) && zero_imm == 0 &&
            Take(rhs, ", ") && Operand(rhs, src) && rhs.empty()) {
            const auto src_it = defs.find(src);
            return src_it != defs.end() && src_it->second.starts_with("phi i32 ");
        }
    }
    return false;
}

bool IsReadOnlyDxilHandleOp(Text op) {
    return op.starts_with("rawBufferLoad.") ||
           op.starts_with("bufferLoad.") ||
           op.starts_with("cbufferLoadLegacy.") ||
           op.starts_with("cbufferLoad.") ||
           op.starts_with("getDimensions(") ||
           op.starts_with("textureLoad.") ||
           op.starts_with("texture2DMSGetSamplePosition(") ||
           op.starts_with("sample.") ||
           op.starts_with("sampleBias.") ||
           op.starts_with("sampleLevel.") ||
           op.starts_with("sampleGrad.") ||
           op.starts_with("sampleCmp.") ||
           op.starts_with("sampleCmpLevelZero.") ||
           op.starts_with("sampleCmpLevel.") ||
           op.starts_with("sampleCmpGrad.") ||
           op.starts_with("sampleCmpBias.") ||
           op.starts_with("textureGather.") ||
           op.starts_with("textureGatherCmp.") ||
           op.starts_with("textureGatherRaw.") ||
           op.starts_with("calculateLOD(");
}

#include "shims/d3d12_xs/d3d12_raw_word_access.inl"

// DXC's numbered SSA disassembly provides a cheap, conservative grammar for
// the bridge's table-base + constant index. Unrecognized consumers, alternate
// resource bindings, or unproven dynamic resource writes leave the guard active.
FiniteDescriptorAccess InspectText(Text text, ComputeBufferAccess* compute) {
    std::vector<DescriptorAccess> reads;
    std::map<UINT, Value> known;
    std::map<UINT, Text> defs;
    std::vector<std::pair<UINT, HeapIndexToken>> heap_handles;
    struct RawAnnotation { UINT out, src, properties, secondary; };
    std::vector<RawAnnotation> annotations;
    std::set<UINT> mutated_handles;
    std::map<UINT, std::vector<Text>> handle_uses;
    std::map<UINT, ComputeBufferAccess::Constant> cbuffers;
    std::set<UINT> metadata_handles;
    bool all_handle_operands_identified = true;

    bool in_function = false, saw_return = false;
    UINT functions = 0;
    while (!text.empty()) {
        const auto pos = text.find('\n');
        auto line = text.substr(0, pos);
        text.remove_prefix(pos == Text::npos ? text.size() : pos + 1);
        if (auto comment = line.find(';'); comment != Text::npos) line = line.substr(0, comment);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\r')) line.remove_suffix(1);
        if (line.starts_with("define ")) {
            if (++functions != 1 || !line.starts_with("define void @") || !line.ends_with("() {")) return {};
            in_function = true;
            continue;
        }
        if (line == "}") { in_function = false; continue; }
        if (!in_function || line.empty()) continue;
        while (line.starts_with(" ")) line.remove_prefix(1);
        if (line == "ret void") saw_return = true;
        UINT out{}, src{}, imm{};
        const bool assigned = Operand(line, out) && Take(line, " = ");
        if (assigned) defs.emplace(out, line);
        if (!assigned &&
            (line.starts_with("call void @llvm.lifetime.start(") || line.starts_with("call void @llvm.lifetime.end(")) &&
            line.find("%dx.types.Handle") == Text::npos) {
            continue;
        }
        if (line.find('@') != Text::npos && !line.starts_with("call ") && !HasOnlySafeModuleGlobals(line)) return {};
        if (line.find("call ") != Text::npos && !line.starts_with("call ")) return {};
        if (line.starts_with("call ") && (line.find(" @dx.op.") == Text::npos || !line.ends_with(")"))) return {};
        if (line.find("@dx.op.createHandle") != Text::npos && !line.starts_with("call %dx.types.Handle @dx.op.")) return {};
        if (line.find("@dx.op.callShader") != Text::npos || line.find("@dx.op.traceRay") != Text::npos) return {};
        if (line.find("%dx.types.Handle") != Text::npos && !line.starts_with("call ")) return {};
        if (compute) {
            constexpr Text tag = "%dx.types.Handle ";
            for (auto at = line.find(tag); at != Text::npos; at = line.find(tag, at + tag.size())) {
                auto arg = line.substr(at + tag.size());
                UINT handle{};
                if (Operand(arg, handle)) handle_uses[handle].push_back(line);
                else if (!arg.starts_with("@dx.op.")) all_handle_operands_identified = false;
            }
        }
        if (compute && !line.starts_with("call %dx.types.Handle @dx.op.") &&
            line.find("%dx.types.Handle") != Text::npos) {
            const auto dxop_pos = line.find(" @dx.op.");
            if (dxop_pos == Text::npos) return {};
            const Text op = line.substr(dxop_pos + 8);
            if (!IsReadOnlyDxilHandleOp(op)) {
                constexpr Text kHandleTy = "%dx.types.Handle";
                for (std::size_t hpos = op.find(kHandleTy); hpos != Text::npos;
                     hpos = op.find(kHandleTy, hpos + kHandleTy.size())) {
                    Text arg = op.substr(hpos + kHandleTy.size());
                    UINT hid{};
                    if (!Take(arg, " ") || !Operand(arg, hid)) return {};
                    mutated_handles.insert(hid);
                }
            }
        }
        if (Take(line, "call %dx.types.Handle @dx.op.")) {
            if (!assigned) return {};
            if (Take(line, "createHandleFromBinding(i32 217, %dx.types.ResBind { i32 999, i32 999, i32 31, i8 ")) {
                if (line == "2 }, i32 999, i1 false)") known.emplace(out, Value{ValueKind::TableCBuffer});
                else if (line == "0 }, i32 999, i1 false)") metadata_handles.insert(out);
                else return {};
            } else if (Take(line, "createHandleFromBinding(i32 217, %dx.types.ResBind { i32 998, i32 998, i32 31, i8 ")) {
                if (line == "2 }, i32 998, i1 false)" || line == "0 }, i32 998, i1 false)") metadata_handles.insert(out);
                else return {};
            } else if (Take(line, "createHandleFromBinding(i32 217, %dx.types.ResBind { i32 997, i32 997, i32 31, i8 ")) {
                if (line == "0 }, i32 997, i1 false)") metadata_handles.insert(out);
                else return {};
            } else if (compute && Take(line, "createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")) {
                UINT first{}, last{}, space{}, reg{};
                if (!Number(line, first) || !Take(line, ", i32 ") || !Number(line, last) ||
                    !Take(line, ", i32 ") || !Number(line, space) || !Take(line, ", i8 2 }, i32 ") ||
                    !Number(line, reg) || line != ", i1 false)" || first != last || first != reg) return {};
                compute->constants.push_back({reg, space});
                cbuffers.emplace(out, ComputeBufferAccess::Constant{reg, space});
            } else if (Take(line, "annotateHandle(i32 216, %dx.types.Handle ") && Operand(line, src)) {
                UINT properties{}, secondary{};
                if (!Take(line, ", %dx.types.ResourceProperties { i32 ") || !Number(line, properties) ||
                    !Take(line, ", i32 ") || !Number(line, secondary) || line != " })") return {};
                const auto found = known.find(src);
                if (compute && properties == 13 && cbuffers.contains(src))
                    cbuffers.emplace(out, cbuffers.at(src));
                if (compute && (properties == 11 || properties == 13) && secondary == 0 && metadata_handles.contains(src))
                    metadata_handles.insert(out);
                if (found != known.end() && found->second.kind == ValueKind::TableCBuffer)
                    known.emplace(out, found->second);
                else if (compute)
                    annotations.push_back({out, src, properties, secondary});
            } else if (Take(line, "createHandleFromHeap(i32 218, i32 ")) {
                HeapIndexToken tok{};
                if (!ParseHeapIndexToken(line, tok)) return {};
                if (line == ", i1 true, i1 true)" || line == ", i1 true, i1 false)") continue;
                if (line != ", i1 false, i1 true)" && line != ", i1 false, i1 false)") return {};
                heap_handles.emplace_back(out, tok);
            } else return {};
        } else if (assigned && Take(line, "call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle ") &&
                   Operand(line, src) && Take(line, ", i32 ") && Number(line, imm) && line == ")") {
            const auto val = known.find(src);
            if (val != known.end() && val->second.kind == ValueKind::TableCBuffer && imm < 16)
                known.emplace(out, Value{ValueKind::TableRow, imm});
        } else if (assigned && Take(line, "extractvalue %dx.types.CBufRet.i32 ") &&
                   Operand(line, src) && Take(line, ", ") && Number(line, imm) && line.empty()) {
            const auto val = known.find(src);
            if (val != known.end() && val->second.kind == ValueKind::TableRow && imm < 4)
                known.emplace(out, Value{ValueKind::TableIndex, val->second.index * 4 + imm});
        } else if (assigned && Take(line, "add ")) {
            Take(line, "nuw "); Take(line, "nsw ");
            if (!Take(line, "i32 ")) continue;
            Text alt = line;
            const bool reg_first = Operand(line, src) && Take(line, ", ") && Number(line, imm) && line.empty();
            const bool imm_first = !reg_first && Number(alt, imm) && Take(alt, ", ") && Operand(alt, src) && alt.empty();
            if (!reg_first && !imm_first) continue;
            const auto val = known.find(src);
            if (val != known.end() && val->second.kind == ValueKind::TableIndex && imm <= UINT_MAX - val->second.offset)
                known.emplace(out, Value{ValueKind::TableIndex, val->second.index, imm + val->second.offset});
        }
    }
    if (in_function || !saw_return || functions != 1) return {};

    if (!compute) {
        for (const auto& [hid, tok] : heap_handles) {
            (void)hid;
            const auto resolved = ResolveHeapIndex(tok, known, defs, false);
            if (resolved.static_slots.size() != 1 || resolved.has_zero_imm ||
                resolved.has_unbounded || !resolved.all_bounded)
                return {};
            const auto access = resolved.static_slots.front();
            if (std::find(reads.begin(), reads.end(), access) == reads.end()) {
                if (reads.size() >= 64) return {};
                reads.push_back(access);
            }
        }
        return reads;
    }

    std::map<UINT, std::pair<HeapIndexToken, ResolvedHeapIndex>> handle_map;
    for (const auto& [hid, tok] : heap_handles) {
        handle_map.emplace(hid, std::make_pair(tok, ResolveHeapIndex(tok, known, defs, true)));
    }

    std::map<UINT, std::pair<bool, bool>> classified_handles; // hid -> (is_buffer, writable)
    auto upsert_slot = [&](UINT table, UINT offset, UINT kind, bool writable, bool mutates) -> bool {
        const auto old = std::find_if(compute->slots.begin(), compute->slots.end(), [&](const auto& s) {
            return s.table == table && s.offset == offset;
        });
        if (old == compute->slots.end()) {
            if (compute->slots.size() >= 512) return false;
            compute->slots.push_back({table, offset, kind, writable, mutates});
            const DescriptorAccess access{table, offset};
            if (std::find(reads.begin(), reads.end(), access) == reads.end())
                reads.push_back(access);
            return true;
        }
        if (kind >= 10 || old->kind >= 10) {
            if (old->kind != kind || old->writable != writable) return false;
            old->mutates = old->mutates || mutates;
            return true;
        }
        if (old->writable != writable) return false;
        old->mutates = old->mutates || mutates;
        return true;
    };

    for (const auto& ann : annotations) {
        const auto hm = handle_map.find(ann.src);
        if (hm == handle_map.end()) continue;
        const auto kind = ann.properties & 0xffu;
        const bool writable = (ann.properties & 0x1000u) != 0;
        const bool mutates = writable && mutated_handles.contains(ann.out);
        const auto flags = ann.properties & ~0x10ffu;
        if (flags != 0 || kind < 1 || kind > 12) return {};
        const bool is_buffer = kind >= 10 && kind <= 12;

        const auto [cit, inserted] = classified_handles.emplace(ann.src, std::make_pair(is_buffer, writable));
        if (!inserted) {
            if (cit->second.first != is_buffer) return {};
            if (is_buffer && cit->second.second != writable) return {};
        }

        const auto& [tok, resolved] = hm->second;
        const bool single_static = resolved.static_slots.size() == 1 && !resolved.has_zero_imm &&
                                   !resolved.has_unbounded && resolved.all_bounded;
        if (is_buffer) {
            if (writable) {
                if (resolved.static_slots.empty() || resolved.has_unbounded || !resolved.all_bounded)
                    return {};
                for (const auto& acc : resolved.static_slots) {
                    if (!upsert_slot(acc.table, acc.slot, kind, true, mutates)) return {};
                }
            } else {
                if (single_static) {
                    const auto acc = resolved.static_slots.front();
                    if (!upsert_slot(acc.table, acc.slot, kind, false, false)) return {};
                } else if ((!resolved.has_unbounded && resolved.all_bounded) || IsControlFlowPhiIndex(tok, defs)) {
                    compute->has_dynamic_readonly_buffer_srv = true;
                } else {
                    return {};
                }
            }
        } else {
            if (single_static) {
                const auto acc = resolved.static_slots.front();
                if (!upsert_slot(acc.table, acc.slot, kind, writable, mutates)) return {};
            } else {
                compute->has_dynamic_texture_handle = true;
            }
        }
    }
    if (classified_handles.size() != handle_map.size()) return {};
    if (all_handle_operands_identified && !compute->has_dynamic_readonly_buffer_srv && !compute->has_dynamic_texture_handle) {
        const RawWordExpressions expressions{defs, known, cbuffers, metadata_handles};
        for (auto& slot : compute->slots) {
            if (slot.writable || slot.kind != 11) continue;
            const DescriptorAccess target{slot.table, slot.offset};
            std::vector<ComputeBufferAccess::Read> reads_for_slot;
            bool complete = true;
            for (const auto& ann : annotations) {
                const auto map = handle_map.find(ann.src);
                if (map == handle_map.end()) continue;
                const auto& resolved = map->second.second;
                if (std::find(resolved.static_slots.begin(), resolved.static_slots.end(), target) == resolved.static_slots.end())
                    continue;
                if (resolved.static_slots.size() != 1 || resolved.has_zero_imm || resolved.has_unbounded || !resolved.all_bounded ||
                    ann.properties != 11 || ann.secondary || !std::all_of(handle_uses[ann.src].begin(), handle_uses[ann.src].end(),
                        [](Text use) { return use.starts_with("call %dx.types.Handle @dx.op.annotateHandle("); })) {
                    complete = false;
                    break;
                }
                for (Text use : handle_uses[ann.out]) {
                    RawWordExpressions::Load load{};
                    ComputeBufferAccess::Read read;
                    if (!RawWordExpressions::ParseLoad(use, load) || load.handle != ann.out ||
                        !expressions.Address(load.address, target, read) || reads_for_slot.size() >= 64) {
                        complete = false;
                        break;
                    }
                    read.bytes = 4 * std::bit_width(load.mask);
                    reads_for_slot.push_back(read);
                }
                if (!complete) break;
            }
            if (complete) slot.finite_reads = std::move(reads_for_slot);
        }
    }
    return reads;
}

FiniteDescriptorAccess InspectDescriptorAccess(const D3D12_SHADER_BYTECODE& shader, ComputeBufferAccess* compute = nullptr) {
    if (!shader.BytecodeLength) return std::vector<DescriptorAccess>{};
    const auto* bytes = static_cast<const unsigned char*>(shader.pShaderBytecode);
    const SIZE_T max_bytecode_bytes = compute ? (16u << 20) : 65536u;
    if (!bytes || shader.BytecodeLength < 32 || shader.BytecodeLength > max_bytecode_bytes ||
        std::memcmp(bytes, "DXBC", 4) || std::all_of(bytes + 4, bytes + 20, [](auto b) { return b == 0; })) return {};
    static const HMODULE module = [] {
        HMODULE loaded{};
        if (GetModuleHandleExW(0, L"dxcompiler.dll", &loaded)) return loaded;
        HMODULE self{};
        wchar_t path[MAX_PATH]{};
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&InspectDescriptorAccess), &self)) return static_cast<HMODULE>(nullptr);
        const auto n = GetModuleFileNameW(self, path, MAX_PATH);
        if (!n || n >= MAX_PATH) return static_cast<HMODULE>(nullptr);
        const auto dll = std::filesystem::path(path).parent_path() / L"dxcompiler.dll";
        return LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    }();
    if (!module) return {};
    const auto create = reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(module, "DxcCreateInstance"));
    ComPtr<IDxcCompiler3> dxc;
    if (!create || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc)))) return {};
    DxcBuffer buffer{bytes, shader.BytecodeLength, DXC_CP_ACP};
    ComPtr<IDxcResult> result;
    ComPtr<IDxcBlobUtf8> ir;
    HRESULT status = E_FAIL;
    if (FAILED(dxc->Disassemble(&buffer, IID_PPV_ARGS(&result))) || !result ||
        FAILED(result->GetStatus(&status)) || FAILED(status) || FAILED(result->GetOutput(DXC_OUT_DISASSEMBLY, IID_PPV_ARGS(&ir), nullptr)) || !ir) return {};
    return InspectText(Text(ir->GetStringPointer(), ir->GetStringLength()), compute);
}
} // namespace

FiniteDescriptorAccess InspectComputeBufferAccess(const D3D12_SHADER_BYTECODE& shader, ComputeBufferAccess& result) {
    ComputeBufferAccess candidate;
    auto reads = InspectDescriptorAccess(shader, &candidate);
    if (reads) result = std::move(candidate);
    return reads;
}

FiniteDescriptorAccess DescriptorAccessCache::Get(const std::shared_ptr<const Bytecode>& shader) {
    std::shared_ptr<Entry> entry;
    {
        std::lock_guard lock(mutex_);
        const auto key = shader.get();
        auto it = shaders_.find(key);
        if (it != shaders_.end() && !it->second->owner.expired()) {
            entry = it->second;
        } else {
            entry = std::make_shared<Entry>();
            entry->owner = shader;
            if (it != shaders_.end()) {
                it->second = entry;
            } else {
                // Insertion stays exception safe. After it succeeds, eviction has constant cost.
                shaders_.emplace(key, entry);
                auto& oldest = insertion_order_[next_];
                if (oldest) shaders_.erase(oldest);
                oldest = key;
                next_ = (next_ + 1) % insertion_order_.size();
            }
        }
    }
    // Distinct DXIL stages can be inspected concurrently. All live users of
    // this cache entry see the same completed classification.
    std::call_once(entry->once, [&] {
        entry->reads = InspectDescriptorAccess({shader->data(), shader->size()});
    });
    return entry->reads;
}
} // namespace xsx::d3d
