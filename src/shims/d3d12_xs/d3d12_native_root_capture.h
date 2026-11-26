#pragma once

#include "shims/d3d12_xs/d3d12_compute_alias_mode.h"
#include <d3d12.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <ostream>

namespace xsx::d3d {

// Shadow only calls actually sent to the native list. Zero sequence means that
// a value has not been observed or can no longer be inferred.
struct NativeRootCapture {
    inline static constexpr GUID indirect_mask_key{0x852dda28, 0x32c0, 0x4144, {0xba,0xa2,0x16,0xfe,0x9b,0xfd,0x46,0xf9}};
    static bool MeshSrvProbeEnabled() noexcept {
#ifdef XSX_ENABLE_TRACE_OP
        static const bool enabled = [] {
            wchar_t value[2]{};
            const auto length = GetEnvironmentVariableW(L"XSX_PROBE_MESH_ROOT_SRV", value, 2);
            return length != 0 && (length != 1 || value[0] != L'0');
        }();
        return enabled;
#else
        return false;
#endif
    }
    static bool Enabled() noexcept {
        static const bool enabled = GetEnvironmentVariableW(L"XSX_CAPTURE_DRAW_PROGRAM", nullptr, 0) != 0 ||
            GetEnvironmentVariableW(L"XSX_CAPTURE_PRODUCER_UAVS", nullptr, 0) != 0;
        return enabled || MeshSrvProbeEnabled() || ControlledComputeAliasMode() != ComputeAliasMode::disabled;
    }
    static UINT64 IndirectRootMask(const D3D12_COMMAND_SIGNATURE_DESC& desc) noexcept {
        UINT64 mask{};
        for (UINT i = 0; i < desc.NumArgumentDescs; ++i) {
            const auto& a = desc.pArgumentDescs[i];
            UINT index{};
            switch (a.Type) {
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: index = a.Constant.RootParameterIndex; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW: index = a.ConstantBufferView.RootParameterIndex; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW: index = a.ShaderResourceView.RootParameterIndex; break;
            case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: index = a.UnorderedAccessView.RootParameterIndex; break;
            default: continue;
            }
            if (index < 64) mask |= UINT64{1} << index;
        }
        return mask;
    }
    struct Value {
        UINT64 value = 0, sequence = 0;
    };
    struct RootUav {
        UINT64 guest = 0, native = 0, sequence = 0;
    };
    struct Stage {
        ID3D12RootSignature* root = nullptr;
        UINT64 root_sequence = 0, root_heap_sequence = 0;
        UINT bases_parameter = UINT_MAX, metadata_parameter = UINT_MAX;
        bool direct = false;
        std::array<Value, 2> bases{};
        std::array<Value, 64> tables{};
        Value metadata{};
        std::array<RootUav, 64> direct_uavs{};
        UINT64 direct_uav_mask = 0;
#ifdef XSX_ENABLE_TRACE_OP
        struct LastSrv {
            UINT index = UINT_MAX, staged_bytes = 0;
            UINT64 guest = 0, native = 0;
            std::array<UINT, 32> staged_header{};
        } last_srv;
#endif
        void ForgetDirectView(UINT index) noexcept {
#ifdef XSX_ENABLE_TRACE_OP
            if (last_srv.index == index) last_srv = {};
#endif
            if (index >= direct_uavs.size() || !(direct_uav_mask & (UINT64{1} << index))) return;
            direct_uavs[index] = {};
            direct_uav_mask &= ~(UINT64{1} << index);
        }
    };
    Stage graphics, compute;
    struct ConstantWords {
        std::array<UINT, 8> values{};
        UINT known = 0;
    };
    std::array<ConstantWords, 64> compute_constants{};
    UINT64 compute_constant_mask = 0;
    ID3D12DescriptorHeap* resources = nullptr;
    ID3D12DescriptorHeap* samplers = nullptr;
    UINT64 sequence = 0, heap_set = 0, heap_changed = 0, bundle = 0, indirect = 0;

    Stage& Pipeline(bool cs) noexcept { return cs ? compute : graphics; }

    void ForgetComputeConstants(UINT64 mask) noexcept {
        for (auto touched = compute_constant_mask & mask; touched; touched &= touched - 1)
            compute_constants[std::countr_zero(touched)].known = 0;
        compute_constant_mask &= ~mask;
    }
    void ForgetViewConstants(bool cs, UINT index) noexcept {
        if (cs && index < compute_constants.size()) ForgetComputeConstants(UINT64{1} << index);
    }

    void Heaps(ID3D12DescriptorHeap* res, ID3D12DescriptorHeap* samp) noexcept {
        heap_set = ++sequence;
        if (!heap_changed || res != resources || samp != samplers) {
            resources = res;
            samplers = samp;
            heap_changed = heap_set;
            graphics.tables = {};
            compute.tables = {};
        }
    }
    void Root(bool cs, ID3D12RootSignature* root, UINT bases, UINT metadata, bool direct) noexcept {
        auto& s = Pipeline(cs);
        if (s.root != root) {
            s = {};
            if (cs) ForgetComputeConstants(UINT64_MAX);
        }
        s.root = root;
        s.root_sequence = ++sequence;
        s.root_heap_sequence = heap_changed;
        s.bases_parameter = bases;
        s.metadata_parameter = metadata;
        s.direct = direct;
    }
    void Table(bool cs, UINT index, UINT64 handle) noexcept {
        auto& s = Pipeline(cs);
        ForgetViewConstants(cs, index);
        s.ForgetDirectView(index);
        if (index == s.metadata_parameter) s.metadata = {};
        if (index == s.bases_parameter) s.bases = {};
        if (index < s.tables.size()) s.tables[index] = {handle, ++sequence};
    }
    void Constants(bool cs, UINT index, UINT offset, UINT count, const void* values, bool guest_write = false) noexcept {
        if (!count || !values) return;
        auto& s = Pipeline(cs);
        s.ForgetDirectView(index);
        if (index == s.metadata_parameter) s.metadata = {};
        if (cs && index < compute_constants.size()) {
            auto& words = compute_constants[index];
            if (offset < words.values.size()) {
                const UINT n = (std::min)(count, static_cast<UINT>(words.values.size()) - offset);
                const UINT written = ((1u << n) - 1u) << offset;
                const UINT64 parameter = UINT64{1} << index;
                if (guest_write) {
                    std::memcpy(words.values.data() + offset, values, n * sizeof(UINT));
                    words.known |= written;
                    compute_constant_mask |= parameter;
                } else {
                    // Internal table-base writes can supersede just part of a guest write.
                    words.known &= ~written;
                    if (!words.known) compute_constant_mask &= ~parameter;
                }
            }
        }
        if (index != s.bases_parameter || offset >= s.bases.size()) return;
        ++sequence;
        for (UINT i = 0; i < count && offset + i < s.bases.size(); ++i) {
            UINT value{};
            std::memcpy(&value, static_cast<const char*>(values) + i * sizeof(UINT), sizeof(value));
            s.bases[offset + i] = {value, sequence};
        }
    }
    void Srv(bool cs, UINT index, UINT64 address) noexcept {
        auto& s = Pipeline(cs);
        ForgetViewConstants(cs, index);
        s.ForgetDirectView(index);
        if (index == s.bases_parameter) s.bases = {};
        if (index == s.metadata_parameter) s.metadata = {address, ++sequence};
    }
    void OtherRootView(bool cs, UINT index) noexcept {
        auto& s = Pipeline(cs);
        ForgetViewConstants(cs, index);
        s.ForgetDirectView(index);
        if (index == s.metadata_parameter) s.metadata = {};
        if (index == s.bases_parameter) s.bases = {};
    }
    void Uav(bool cs, UINT index, UINT64 guest, UINT64 native) noexcept {
        OtherRootView(cs, index);
        auto& s = Pipeline(cs);
        if (index < s.direct_uavs.size()) {
            s.direct_uavs[index] = {guest, native, ++sequence};
            s.direct_uav_mask |= UINT64{1} << index;
        }
    }
    // An opaque indirect signature can reset root constants or root descriptors.
    // A bundle can also change the root signature. Do not guess its final state.
    void Indirect(bool cs, UINT64 mask) noexcept {
        if (!mask) return;
        auto& s = Pipeline(cs);
        if (cs) ForgetComputeConstants(mask);
        const auto affected = [mask](UINT i) { return i < 64 && (mask & (UINT64{1} << i)); };
        if (affected(s.bases_parameter)) s.bases = {};
        if (affected(s.metadata_parameter)) s.metadata = {};
#ifdef XSX_ENABLE_TRACE_OP
        if (affected(s.last_srv.index)) s.last_srv = {};
#endif
        for (UINT64 touched = s.direct_uav_mask & mask; touched; touched &= touched - 1)
            s.ForgetDirectView(std::countr_zero(touched));
        indirect = ++sequence;
    }
    void OpaqueBundle() noexcept {
        bundle = ++sequence;
        graphics = {}; compute = {};
        ForgetComputeConstants(UINT64_MAX);
        heap_set = heap_changed = 0;
        resources = samplers = nullptr;
    }
    void ReportComputeConstants(std::ostream& out, UINT64 overridden, bool external) const {
        if (external || !compute.root) {
            out << " unavailable=" << (external ? "external_native" : "unknown_root");
            return;
        }
        const UINT64 visible = compute_constant_mask & ~overridden;
        out << " parameters=0x" << std::hex << visible << " overridden=0x" << overridden << std::dec;
        for (auto mask = visible; mask; mask &= mask - 1) {
            const auto index = std::countr_zero(mask);
            const auto& words = compute_constants[index];
            out << " {root=" << index << " known=0x" << std::hex << words.known << std::dec;
            for (UINT i = 0; i < words.values.size(); ++i)
                if (words.known & (1u << i)) out << " d" << i << '=' << words.values[i];
            out << '}';
        }
    }
    void Report(std::ostream& out, bool exposed, UINT64 expected_metadata) const {
        out << "native_heap recordings " << sequence << " last_set " << heap_set
            << " last_change " << heap_changed << " resource " << resources << " sampler " << samplers
            << " external_native_handle_exposed " << exposed << " last_opaque_bundle " << bundle
            << " last_opaque_indirect " << indirect << '\n';
        for (bool cs : {false, true}) {
            const auto& s = cs ? compute : graphics;
            const char* stage = cs ? "compute" : "graphics";
            const bool heap_before_root = s.root_heap_sequence != 0 && s.root_heap_sequence == heap_changed &&
                (!s.direct || (resources && samplers));
            out << "native_root " << stage << " object " << s.root << " last_set " << s.root_sequence
                << " heap_change_at_set " << s.root_heap_sequence << " directly_indexed " << s.direct
                << " matching_heap_before_root " << heap_before_root
                << " metadata_param " << s.metadata_parameter << " bases_param " << s.bases_parameter << '\n';
            out << "native_metadata " << stage << " last_set " << s.metadata.sequence << " va " << std::hex
                << s.metadata.value << " expected_heap_va " << expected_metadata << std::dec << '\n';
            for (UINT i = 0; i < s.bases.size(); ++i)
                out << "native_table " << stage << " index " << i << " native_handle " << std::hex
                    << s.tables[i].value << std::dec << " handle_last_set " << s.tables[i].sequence
                    << " b999 " << s.bases[i].value << " b999_last_set " << s.bases[i].sequence << '\n';
        }
    }
};

} // namespace xsx::d3d
