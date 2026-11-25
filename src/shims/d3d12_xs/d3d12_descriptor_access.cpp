#include "shims/d3d12_xs/d3d12_descriptor_access.h"

#include <dxcapi.h>
#include <wrl/client.h>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <map>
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

// DXC's numbered SSA disassembly provides a cheap, conservative grammar for
// the bridge's table-base + constant index. Unrecognized consumers, alternate
// resource bindings, or dynamic resource indices leave the old path in force.
FiniteDescriptorAccess InspectText(Text text, ComputeBufferAccess* compute) {
    std::vector<DescriptorAccess> reads;
    std::map<UINT,Value> known;
    std::map<UINT, DescriptorAccess> heap_handles;
    std::map<UINT, bool> classified;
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
        if (line.find('@') != Text::npos && !line.starts_with("call ")) return {};
        if (line.find("call ") != Text::npos && !line.starts_with("call ")) return {};
        if (line.starts_with("call ") && (line.find(" @dx.op.") == Text::npos || !line.ends_with(")"))) return {};
        if (line.find("@dx.op.createHandle") != Text::npos && !line.starts_with("call %dx.types.Handle @dx.op.")) return {};
        if (line.find("@dx.op.callShader") != Text::npos || line.find("@dx.op.traceRay") != Text::npos) return {};
        if (compute && line.find("%dx.types.Handle") != Text::npos && !line.starts_with("call ")) return {};
        if (Take(line, "call %dx.types.Handle @dx.op.")) {
            if (!assigned) return {};
            if (Take(line, "createHandleFromBinding(i32 217, %dx.types.ResBind { i32 999, i32 999, i32 31, i8 ")) {
                if (line == "2 }, i32 999, i1 false)") known.emplace(out, Value{ValueKind::TableCBuffer});
                else if (line != "0 }, i32 999, i1 false)") return {};
            } else if (compute && Take(line, "createHandleFromBinding(i32 217, %dx.types.ResBind { i32 ")) {
                UINT first{}, last{}, space{}, reg{};
                if (!Number(line, first) || !Take(line, ", i32 ") || !Number(line, last) ||
                    !Take(line, ", i32 ") || !Number(line, space) || !Take(line, ", i8 2 }, i32 ") ||
                    !Number(line, reg) || line != ", i1 false)" || first != last || first != reg) return {};
                compute->constants.push_back({reg, space});
            } else if (Take(line, "annotateHandle(i32 216, %dx.types.Handle ") && Operand(line, src)) {
                if (compute) {
                    if (auto binding = heap_handles.find(src); binding != heap_handles.end()) {
                        UINT properties{}, secondary{};
                        if (!Take(line, ", %dx.types.ResourceProperties { i32 ") || !Number(line, properties) ||
                            !Take(line, ", i32 ") || !Number(line, secondary) || line != " })") return {};
                        // DXIL resource kinds 10/11/12 are typed/raw/structured buffers.
                        // Bit 12 marks a writable view. Reject counters, ROV and coherent variants.
                        const auto kind = properties & 0xffu;
                        if (kind < 10 || kind > 12 || (properties & ~0x10ffu)) return {};
                        const bool writable = (properties & 0x1000u) != 0;
                        const auto [it, inserted] = classified.emplace(src, writable);
                        if (!inserted && it->second != writable) return {};
                        const auto [table, slot] = binding->second;
                        const auto old = std::find_if(compute->slots.begin(), compute->slots.end(), [&](const auto& s) {
                            return s.table == table && s.offset == slot;
                        });
                        if (old == compute->slots.end()) compute->slots.push_back({table, slot, kind, writable});
                        else if (old->writable != writable || old->kind != kind) return {};
                    }
                }
                const auto found = known.find(src);
                if (found != known.end() && found->second.kind == ValueKind::TableCBuffer)
                    known.emplace(out, found->second);
            } else if (Take(line, "createHandleFromHeap(i32 218, i32 ")) {
                if (!Operand(line, src)) { if (!Number(line, imm)) return {}; src = UINT_MAX; }
                if (line == ", i1 true, i1 true)" || line == ", i1 true, i1 false)") continue;
                if (line != ", i1 false, i1 true)" && line != ", i1 false, i1 false)") return {};
                const auto val = known.find(src);
                if (val == known.end() || val->second.kind != ValueKind::TableIndex) return {};
                const DescriptorAccess access{val->second.index, val->second.offset};
                if (compute) heap_handles.emplace(out, access);
                if (std::find(reads.begin(), reads.end(), access) == reads.end()) {
                    if (reads.size() >= 64) return {};
                    reads.push_back(access);
                }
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
            if (!Take(line, "i32 ") || !Operand(line, src) || !Take(line, ", ") || !Number(line, imm) || !line.empty())
                continue;
            const auto val = known.find(src);
            if (val != known.end() && val->second.kind == ValueKind::TableIndex && imm <= UINT_MAX - val->second.offset)
                known.emplace(out, Value{ValueKind::TableIndex, val->second.index, imm + val->second.offset});
        }
    }
    if (compute && heap_handles.size() != classified.size()) return {};
    if (in_function || !saw_return || functions != 1) return {};
    return reads;
}

FiniteDescriptorAccess InspectDescriptorAccess(const D3D12_SHADER_BYTECODE& shader, ComputeBufferAccess* compute = nullptr) {
    if (!shader.BytecodeLength) return std::vector<DescriptorAccess>{};
    const auto* bytes = static_cast<const unsigned char*>(shader.pShaderBytecode);
    if (!bytes || shader.BytecodeLength < 32 || shader.BytecodeLength > 65536 ||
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
