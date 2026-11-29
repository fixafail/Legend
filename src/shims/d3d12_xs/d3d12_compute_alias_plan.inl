// Included after XboxDevice, XboxDescriptorHeap, the VA index and native root capture.
struct ComputeAliasBinding {
    UINT table{}, offset{}, slot{}, metadata{};
    UINT expected_kind{};
    bool expected_writable{};
    bool shader_writes = true;
    bool is_buffer = true;
    bool deferred_upload = false;
    bool staged_input_upload = false;
    bool null_zero_descriptor = false;
    UINT64 guest_slot_va{};
    UINT64 deferred_guest_va{}, deferred_bytes{};
    UINT64 read_offset{}, read_bytes{}; // bounded footprint relative to the native raw SRV
    ProducerUavSlots::Observation observation;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource;
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    SIZE_T canonical{};
    bool SameAccess(const ComputeAliasBinding& other, InputUploadPool* input_pool = nullptr) const noexcept {
        if (is_buffer != other.is_buffer || shader_writes != other.shader_writes ||
            deferred_upload != other.deferred_upload ||
            staged_input_upload != other.staged_input_upload ||
            null_zero_descriptor != other.null_zero_descriptor)
            return false;
        if (!is_buffer)
            return !observation.known && !other.observation.known &&
                   observation.token == other.observation.token && canonical == other.canonical &&
                   metadata == other.metadata;
        if (null_zero_descriptor)
            return observation.known && other.observation.known && !observation.view.resource &&
                   !other.observation.view.resource && observation.view.writable == other.observation.view.writable &&
                   guest_slot_va == other.guest_slot_va;
        if (deferred_upload)
            return observation.known && other.observation.known &&
                   !observation.view.writable && !other.observation.view.writable &&
                   (observation.view.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 &&
                   (other.observation.view.flags & D3D12_BUFFER_SRV_FLAG_RAW) != 0 &&
                   deferred_guest_va == other.deferred_guest_va &&
                   deferred_bytes == other.deferred_bytes &&
                   (metadata & ~0x3fffffffu) == 0 && (other.metadata & ~0x3fffffffu) == 0;
        const auto& a = observation.view;
        const auto& b = other.observation.view;
        if (staged_input_upload && input_pool) {
            return observation.known && other.observation.known &&
                   observation.direct && other.observation.direct &&
                   observation.token == 0 && other.observation.token == 0 &&
                   !a.writable && !b.writable && !a.counter && !b.counter &&
                   a.extent == b.extent && a.format == b.format &&
                   a.flags == b.flags && a.stride == b.stride &&
                   metadata == other.metadata &&
                   input_pool->SameLiveBytes(a.resource, a.first, b.resource, b.first, a.extent);
        }
        return observation.known == other.observation.known && observation.direct == other.observation.direct &&
               observation.token == other.observation.token &&
               observation.has_vsharp == other.observation.has_vsharp &&
               observation.words == other.observation.words &&
               observation.guest_va == other.observation.guest_va && a.resource == b.resource &&
               a.counter == b.counter && a.first == b.first && a.extent == b.extent && a.format == b.format &&
               a.flags == b.flags && a.stride == b.stride && a.writable == b.writable &&
               a.counter_offset == b.counter_offset && metadata == other.metadata;
    }
};

struct ComputeAliasPlan {
    using Native = Microsoft::WRL::ComPtr<ID3D12Resource>;
    struct IndirectInput {
        Native source;
        UINT64 offset{};
        UINT records{}, stride{}, payload{};
        Native copy;
        bool shared{};

        bool Valid() const {
            if (!source) return true;
            const auto desc = source->GetDesc();
            return desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && records && payload &&
                   stride >= payload && !(stride % 4 || offset % 4) && offset <= desc.Width &&
                   UINT64(records) * stride <= desc.Width - offset;
        }

        // A padded signature can have shader-written bytes in its stride padding.
        bool Intersects(UINT64 first, UINT64 extent) const {
            if (!extent || !records || !stride || !payload || first + extent <= offset)
                return false;
            const UINT64 relative = first > offset ? first - offset : 0;
            UINT64 index = relative / stride;
            if (relative % stride >= payload) ++index;
            return index < records && offset + index * stride < first + extent;
        }

        UINT64 CopiedBytes() const { return UINT64(records) * payload; }
    };
    using Inputs = std::array<IndirectInput, 2>;
    Inputs inputs{};
    struct Group {
        Native data;
        D3D12_RESOURCE_STATES previous{};
        bool reads{}, writes{}, indirect{};
        D3D12_RESOURCE_STATES ShaderState() const {
            return writes ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        }
    };
    std::vector<ComputeAliasBinding> bindings;
    std::vector<Group> groups;
    std::vector<Native> scratch;
    std::array<UINT, 2> bases{}, limits{};
    XboxDescriptorHeap* heap{};
    Microsoft::WRL::ComPtr<IUnknown> heap_lifetime;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> enhanced;
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> shadow;
    Native metadata;
    bool incomplete{}, invalid{}, inferred_alias{};
    bool has_dynamic_readonly_buffer_srv{}, has_dynamic_texture_handle{};
    std::string debug_program;
#ifdef XSX_ENABLE_TRACE_OP
    struct GuestDescriptorSample {
        UINT64 address{};
        std::array<UINT, 8> words{};
        bool readable{};
        explicit GuestDescriptorSample(UINT64 va) : address(va) {
            SIZE_T copied{};
            readable = address && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                words.data(), sizeof(words), &copied) && copied == sizeof(words);
        }
    };
    std::vector<GuestDescriptorSample> recorded_guest_slots;
#endif
    static ComputeAliasBinding Observe(XboxDevice* device, XboxDescriptorHeap* heap, UINT table, UINT offset,
                                       UINT slot, bool expect_buffer = true, bool expect_writable = false,
                                       UINT expect_kind = 11, UINT64 guest_slot_va = 0,
                                       bool shader_writes = true) {
        ComputeAliasBinding result;
        result.table = table;
        result.offset = offset;
        result.slot = slot;
        result.expected_kind = expect_kind;
        result.expected_writable = expect_writable;
        result.shader_writes = shader_writes;
        result.is_buffer = expect_buffer;
        result.guest_slot_va = guest_slot_va;
        auto& offsets = heap->raw_offsets;
        result.observation = offsets.probe_slots->Read(slot, *device->producer_uavs);
        if (!offsets.ReadForCapture(slot, 1, &result.metadata))
            result.observation.known = false;
        auto& obs = result.observation;
        if (!expect_buffer) {
            if (!obs.known && obs.token) {
                bool writable{};
                GuestViewStore::DescriptorSnapshot snapshot{};
                result.canonical = device->guest_views->Source({obs.token, result.metadata, GuestView::view},
                                                               &result.resource, &writable, &snapshot);
                const bool is_buf_dim = writable ? (snapshot.uav.ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
                                                 : (snapshot.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER);
                if (!result.canonical || writable != expect_writable || is_buf_dim)
                    obs.known = true;
            }
            return result;
        }
        const auto stride = device->native->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const SIZE_T dest_ptr = heap->native->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(slot) * stride;
        const auto deferred = device->guest_views->AddressSrvs(dest_ptr, dest_ptr + 1);
        if (!deferred.empty() && deferred.front().first == dest_ptr) {
            const GuestView dtok = deferred.front().second;
            const UINT64 dbytes = dtok.SubmittedBytes();
            UINT64 late_off = 0;
            if (auto late = LateAddressBacking(dtok, late_off)) {
                if (!obs.known) {
                    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
                    view.Format = DXGI_FORMAT_R32_TYPELESS;
                    view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    UINT disp = 0;
                    if (MakeRawBufferRange(late->GetDesc().Width, late_off, dbytes,
                                           view.Buffer.FirstElement, view.Buffer.NumElements, disp)) {
                        obs.known = true;
                        obs.direct = true;
                        obs.srv = view;
                        obs.view = ProducerUavRegistry::BufferSrv(late.Get(), view, disp);
                        result.metadata = disp;
                    }
                }
            } else if (dbytes && ReadableInputBytes(dtok.value, dbytes) == dbytes) {
                if (!obs.known) {
                    result.deferred_upload = true;
                    result.deferred_guest_va = dtok.value;
                    result.deferred_bytes = dbytes;
                    obs.known = true;
                    obs.view.flags = D3D12_BUFFER_SRV_FLAG_RAW;
                    obs.view.stride = 4;
                    obs.view.extent = dbytes;
                    obs.view.writable = false;
                    return result;
                }
                if (obs.direct && obs.view.resource && !obs.view.writable &&
                    (result.metadata & ~0x3fffffffu) == 0 &&
                    (result.metadata & 0x3fffffffu) < D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT) {
                    D3D12_HEAP_PROPERTIES hp{};
                    if (SUCCEEDED(obs.view.resource->GetHeapProperties(&hp, nullptr)) &&
                        hp.Type == D3D12_HEAP_TYPE_UPLOAD && !UsesDefaultBufferStates(obs.view.resource, hp.Type)) {
                        result.deferred_upload = true;
                        result.deferred_guest_va = dtok.value;
                        result.deferred_bytes = dbytes;
                        result.resource = obs.view.resource;
                        result.srv = obs.srv;
                        return result;
                    }
                }
            }
        }
        if (!obs.known) {
            if (obs.token) {
                bool writable{};
                GuestViewStore::DescriptorSnapshot snapshot{};
                const auto canonical = device->guest_views->Source(
                    {obs.token, result.metadata, GuestView::view}, &result.resource, &writable, &snapshot);
                if (canonical && !writable && snapshot.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER) {
                    result.is_buffer = false;
                    result.canonical = canonical;
                }
            } else if (!obs.direct && guest_slot_va != 0) {
                std::array<UINT, 8> raw_words{};
                SIZE_T copied = 0;
                if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(guest_slot_va),
                                      raw_words.data(), sizeof(raw_words), &copied) &&
                    copied == sizeof(raw_words) &&
                    std::all_of(raw_words.begin(), raw_words.end(), [](UINT w) { return w == 0u; })) {
                    result.null_zero_descriptor = true;
                    obs.known = true;
                    obs.view.writable = expect_writable;
                    obs.view.flags = (expect_kind == 11u) ? D3D12_BUFFER_SRV_FLAG_RAW : 0u;
                    obs.view.format = (expect_kind == 12u) ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_UINT;
                }
            }
            return result;
        }
        GuestViewStore::DescriptorSnapshot snapshot{};
        if (obs.token) {
            bool writable{};
            result.canonical = device->guest_views->Source({obs.token, result.metadata, GuestView::view},
                                                           &result.resource, &writable, &snapshot);
            if (!result.canonical || writable != obs.view.writable ||
                result.resource.Get() != obs.view.resource)
                obs.known = false;
            result.srv = snapshot.srv;
        } else if (obs.direct && obs.view.resource) {
            bool resolved_va = false;
            {
                std::shared_lock lock(g_va_mutex);
                bool ambiguous{};
                const auto hit = g_va_mappings.FindNative(obs.view.address, D3D12_RESOURCE_DIMENSION_BUFFER, true,
                                                    nullptr, &ambiguous);
                if (!ambiguous && !hit.offset && hit.resource == obs.view.resource && hit.resource &&
                    hit.resource->GetGPUVirtualAddress() == obs.view.address) {
                    result.resource = hit.resource;
                    resolved_va = true;
                }
            }
            if (!resolved_va && !obs.view.writable && device->input_pool) {
                if (auto staged = device->input_pool->FindLiveResource(obs.view.resource, obs.view.address)) {
                    result.resource = std::move(staged);
                    result.staged_input_upload = true;
                    resolved_va = true;
                }
            }
            if (!resolved_va)
                obs.known = false;
            result.srv = obs.srv;
        }
        return result;
    }
    bool BoundDirectReads(const ComputeBufferAccess& access, const NativeRootCapture& roots,
                          const XboxRootSignature& sig) {
        if (access.has_dynamic_readonly_buffer_srv || access.has_dynamic_texture_handle) return false;
        if (access.slots.size() != bindings.size()) return false;
        for (const auto& slot : access.slots) {
            const auto active = std::find_if(bindings.begin(), bindings.end(), [&](const auto& b) {
                return b.table == slot.table && b.offset == slot.offset;
            });
            if (active == bindings.end() || slot.kind != 11 || !active->is_buffer ||
                !active->observation.known || active->observation.view.writable != slot.writable) return false;
        }
        bool changed = false;
        for (const auto& slot : access.slots) {
            if (slot.finite_reads.empty()) continue;
            auto it = std::find_if(bindings.begin(), bindings.end(), [&](const auto& b) {
                return b.table == slot.table && b.offset == slot.offset;
            });
            if (it == bindings.end()) continue;
            auto& b = *it;
            const auto& v = b.observation.view;
            if (!b.is_buffer || !b.observation.known || !b.resource || v.writable || b.deferred_upload ||
                b.staged_input_upload || b.srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER ||
                b.srv.Format != DXGI_FORMAT_R32_TYPELESS || b.srv.Buffer.Flags != D3D12_BUFFER_SRV_FLAG_RAW ||
                b.srv.Buffer.StructureByteStride || b.srv.Buffer.FirstElement != v.first / 4 || (v.first & 3) ||
                UINT64(b.srv.Buffer.NumElements) * 4 != v.extent) continue;
            UINT64 begin = UINT64_MAX, end = 0;
            for (const auto& read : slot.finite_reads) {
                UINT64 address = read.displacement;
                if (read.add_metadata) address += b.metadata;
                if (read.reg != UINT_MAX) {
                    bool found = false;
                    for (UINT i = 0; i < sig.num_game_params && i < sig.params.size() && i < roots.compute_constants.size(); ++i) {
                        const auto& p = sig.params[i];
                        if (p.type != D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS || p.shader_register != read.reg ||
                            p.register_space != read.space || read.word >= p.num_32bit_values) continue;
                        const auto& words = roots.compute_constants[i];
                        if (read.word < words.values.size() && (words.known & (1u << read.word))) {
                            address += words.values[read.word];
                            found = true;
                        }
                        break;
                    }
                    if (!found) { end = 0; break; }
                }
                if ((address & 3u) || address + read.bytes > UINT64(UINT_MAX) + 1 ||
                    address + read.bytes > v.extent) { end = 0; break; }
                begin = (std::min)(begin, address);
                end = (std::max)(end, address + read.bytes);
            }
            if (end > begin) {
                b.read_offset = begin;
                b.read_bytes = end - begin;
                changed = true;
            }
        }
        return changed;
    }
    // A native descriptor footprint includes RAW alignment padding. Using the whole native range
    // remains conservative if the shader's byte-index calculation is not independently known.
    void Classify() {
        for (const auto& b : bindings) {
            if (!b.is_buffer) {
                if (b.observation.known)
                    invalid = true;
                continue;
            }
            if (!b.observation.known) {
                incomplete = true;
                continue;
            }
            const auto& v = b.observation.view;
            if (v.counter)
                incomplete = true;
            if (v.resource && (!b.resource || !v.stride || !v.extent || v.first > v.width ||
                               v.extent > v.width - v.first || (b.metadata & 0x3fffffffu) > v.extent))
                incomplete = true;
        }
        for (const auto& a : bindings) {
            if (!a.is_buffer || !a.observation.view.resource || !a.observation.view.writable)
                continue;
            if (has_dynamic_readonly_buffer_srv) {
                inferred_alias = true;
                if (!a.resource) {
                    invalid = true;
                } else if (std::none_of(groups.begin(), groups.end(),
                                        [&](const auto& g) { return g.data == a.resource; })) {
                    groups.push_back({a.resource});
                }
            }
            for (const auto& b : bindings) {
                if (!b.is_buffer || b.observation.view.writable ||
                    a.observation.view.resource != b.observation.view.resource)
                    continue;
                inferred_alias = true;
                if (!a.resource || !b.resource) {
                    invalid = true;
                    continue;
                }
                if (std::none_of(groups.begin(), groups.end(),
                                 [&](const auto& g) { return g.data == a.resource; }))
                    groups.push_back({a.resource});
            }
        }
        for (auto& input : inputs) {
            if (!input.source) continue;
            if (has_dynamic_readonly_buffer_srv) {
                input.shared = inferred_alias = true;
                if (!input.Valid()) invalid = true;
                if (std::none_of(groups.begin(), groups.end(), [&](const Group& g) { return g.data == input.source; }))
                    groups.push_back({input.source});
            }
            for (const auto& b : bindings) {
                if (!b.is_buffer) continue;
                const auto& view = b.observation.view;
                if (view.resource != input.source.Get()) continue;
                input.shared = inferred_alias = true;
                if (!b.resource || !input.Valid() ||
                    (view.writable && b.shader_writes && input.Intersects(view.first, view.extent)))
                    invalid = true;
                if (std::none_of(groups.begin(), groups.end(), [&](const Group& g) { return g.data == input.source; }))
                    groups.push_back({input.source});
            }
        }
        for (auto& g : groups) {
            for (const auto& b : bindings) {
                if (!b.is_buffer || b.resource != g.data) continue;
                g.reads |= !b.observation.view.writable;
                g.writes |= b.observation.view.writable;
            }
            for (const auto& input : inputs) g.indirect |= input.source == g.data;
            if (has_dynamic_readonly_buffer_srv && (g.writes || g.indirect))
                g.reads = true;
        }
        for (const auto& g : groups)
            for (size_t i = 0; i < bindings.size(); ++i) {
                const auto& a = bindings[i];
                if (!a.is_buffer || a.resource != g.data)
                    continue;
                for (size_t j = 0; j < i; ++j) {
                    const auto& b = bindings[j];
                    if (!b.is_buffer || b.resource != g.data)
                        continue;
                    const auto& av = a.observation.view;
                    const auto& bv = b.observation.view;
                    if (!((av.writable && a.shader_writes) || (bv.writable && b.shader_writes)))
                        continue;
                    const auto first_a = av.first + a.read_offset, first_b = bv.first + b.read_offset;
                    if (first_a <= first_b ? first_b - first_a < (a.read_bytes ? a.read_bytes : av.extent)
                                           : first_a - first_b < (b.read_bytes ? b.read_bytes : bv.extent))
                        invalid = true;
                }
            }
    }
    void Reobserve(XboxDevice* device, ComputeAliasPlan& current) const {
        auto* pool = device ? device->input_pool.get() : nullptr;
        for (const auto& b : bindings) {
            auto next = Observe(device, heap, b.table, b.offset, b.slot, b.is_buffer, b.expected_writable,
                                b.expected_kind, b.guest_slot_va, b.shader_writes);
            if (b.read_bytes && b.SameAccess(next, pool)) {
                next.read_offset = b.read_offset;
                next.read_bytes = b.read_bytes;
            }
            current.bindings.push_back(std::move(next));
        }
    }
    bool Current(XboxDevice* device) const {
        ComputeAliasPlan current;
        current.inputs = inputs;
        current.has_dynamic_readonly_buffer_srv = has_dynamic_readonly_buffer_srv;
        current.has_dynamic_texture_handle = has_dynamic_texture_handle;
        Reobserve(device, current);
        current.Classify();
        if (inputs[0].source && current.incomplete) return false;
        if (!inputs[0].source && !inferred_alias && !current.inferred_alias)
            return true;
        if (invalid || current.invalid || incomplete || current.incomplete ||
            groups.size() != current.groups.size())
            return false;
        auto* pool = device ? device->input_pool.get() : nullptr;
        for (size_t i = 0; i < bindings.size(); ++i)
            if (!bindings[i].SameAccess(current.bindings[i], pool))
                return false;
        return true;
    }
    std::string DescribeMismatch(XboxDevice* device) const {
        ComputeAliasPlan current;
        current.inputs = inputs;
        current.has_dynamic_readonly_buffer_srv = has_dynamic_readonly_buffer_srv;
        current.has_dynamic_texture_handle = has_dynamic_texture_handle;
        Reobserve(device, current);
        current.Classify();
        auto* pool = device ? device->input_pool.get() : nullptr;
        std::ostringstream oss;
        oss << "prog=" << (debug_program.empty() ? "?" : debug_program)
            << " rec_inv=" << invalid << " cur_inv=" << current.invalid
            << " rec_inc=" << incomplete << " cur_inc=" << current.incomplete
            << " rec_grp=" << groups.size() << " cur_grp=" << current.groups.size();
        if (invalid || current.invalid) {
            for (const auto& b : current.bindings) {
                const auto& v = b.observation.view;
                oss << " current[t" << b.table << "s" << b.offset << " slot=" << b.slot
                    << " buffer=" << b.is_buffer << " known=" << b.observation.known
                    << " resource=" << v.resource << " writable=" << v.writable << " shader_writes=" << b.shader_writes
                    << " metadata=" << b.metadata << " first=" << v.first << " bytes=" << v.extent << "]";
            }
        }
        for (size_t i = 0; i < bindings.size() && i < current.bindings.size(); ++i) {
            if (!bindings[i].SameAccess(current.bindings[i], pool)) {
                const auto& r = bindings[i];
                const auto& c = current.bindings[i];
                oss << " diff[" << i << ":t" << r.table << "s" << r.offset << "@slot=" << r.slot
                    << " va=0x" << std::hex << r.guest_slot_va << std::dec
                    << " rec{buf=" << r.is_buffer << ",def=" << r.deferred_upload
                    << ",null=" << r.null_zero_descriptor << ",known=" << r.observation.known
                    << ",dir=" << r.observation.direct << ",tok=0x" << std::hex << r.observation.token
                    << ",res=" << r.observation.view.resource << ",meta=0x" << r.metadata << std::dec
                    << ",first=" << r.observation.view.first << ",ext=" << r.observation.view.extent << "}"
                    << " cur{buf=" << c.is_buffer << ",def=" << c.deferred_upload
                    << ",null=" << c.null_zero_descriptor << ",known=" << c.observation.known
                    << ",dir=" << c.observation.direct << ",tok=0x" << std::hex << c.observation.token
                    << ",res=" << c.observation.view.resource << ",meta=0x" << c.metadata << std::dec
                    << ",first=" << c.observation.view.first << ",ext=" << c.observation.view.extent << "}]";
            }
        }
#ifdef XSX_ENABLE_TRACE_OP
        for (size_t i = 0; i < recorded_guest_slots.size(); ++i) {
            const auto& recorded = recorded_guest_slots[i];
            const GuestDescriptorSample submitted(recorded.address);
            oss << " guest[t" << bindings[i].table << "s" << bindings[i].offset << " address=0x"
                << std::hex << recorded.address << std::dec;
            if (recorded.readable && submitted.readable) {
                oss << " state=" << (recorded.words == submitted.words ? "unchanged" : "changed") << std::hex;
                for (UINT word = 0; word < recorded.words.size(); ++word)
                    oss << " " << recorded.words[word] << "/" << submitted.words[word];
                oss << std::dec;
            } else {
                oss << " readable=" << recorded.readable << "/" << submitted.readable;
            }
            oss << "]";
        }
#endif
        return oss.str();
    }
    static void Transition(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                           D3D12_RESOURCE_STATES to) {
        if (from == to)
            return;
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        list->ResourceBarrier(1, &b);
    }
    static D3D12_BARRIER_ACCESS LegacyAccess(D3D12_RESOURCE_STATES state) noexcept {
        if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
            return D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        if (state == D3D12_RESOURCE_STATE_COPY_DEST)
            return D3D12_BARRIER_ACCESS_COPY_DEST;
        if (state == D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE ||
            state == D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE ||
            state ==
                (D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
            return D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        if (state == D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT)
            return D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
        if (state == D3D12_RESOURCE_STATE_COPY_SOURCE)
            return D3D12_BARRIER_ACCESS_COPY_SOURCE;
        // Legacy -> COMMON has completed all earlier accesses. Preserve the complete scope
        // when translating an uncommon compound state.
        return D3D12_BARRIER_ACCESS_COMMON;
    }
    void Enhanced(const Group& g, bool begin) {
        auto compute = D3D12_BARRIER_SYNC_COMPUTE_SHADING;
        D3D12_BARRIER_ACCESS mix{};
        if (g.writes) mix |= D3D12_BARRIER_ACCESS_UNORDERED_ACCESS;
        if (g.reads) mix |= D3D12_BARRIER_ACCESS_SHADER_RESOURCE;
        if (g.indirect) {
            compute |= D3D12_BARRIER_SYNC_EXECUTE_INDIRECT;
            mix |= D3D12_BARRIER_ACCESS_INDIRECT_ARGUMENT;
        }
        D3D12_BUFFER_BARRIER b{begin ? D3D12_BARRIER_SYNC_ALL : compute,
                               begin ? compute : D3D12_BARRIER_SYNC_ALL,
                               begin ? LegacyAccess(g.previous) : mix,
                               begin ? mix : D3D12_BARRIER_ACCESS_COMMON,
                               g.data.Get(),
                               0,
                               UINT64_MAX};
        D3D12_BARRIER_GROUP barriers{};
        barriers.Type = D3D12_BARRIER_TYPE_BUFFER;
        barriers.NumBarriers = 1;
        barriers.pBufferBarriers = &b;
        enhanced->Barrier(1, &barriers);
    }
    bool IsMixed(ID3D12Resource* r) const {
        return std::any_of(groups.begin(), groups.end(), [&](const auto& g) { return g.data.Get() == r && g.reads && g.writes; });
    }
    static HRESULT MakeBuffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE type, Native& out) {
        D3D12_RESOURCE_DESC r{};
        r.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        r.Width = size;
        r.Height = 1;
        r.DepthOrArraySize = 1;
        r.MipLevels = 1;
        r.SampleDesc.Count = 1;
        r.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        D3D12_HEAP_PROPERTIES h{};
        h.Type = type;
        h.CreationNodeMask = h.VisibleNodeMask = 1;
        return device->CreateCommittedResource(
            &h, D3D12_HEAP_FLAG_NONE, &r,
            type == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&out));
    }
    bool MakeSnapshot(ID3D12Device* device) {
        for (auto& input : inputs)
            if (input.shared && FAILED(MakeBuffer(device, UINT64(input.records) * input.stride,
                                                  D3D12_HEAP_TYPE_DEFAULT, input.copy)))
                return false;
        if (std::none_of(groups.begin(), groups.end(), [](const auto& g) { return g.reads && g.writes; }))
            return true;
        const UINT count = private_width[0] + private_width[1];
        if (!count)
            return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, count,
                                      D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&shadow))) ||
            FAILED(MakeBuffer(device, UINT64(count) * 4, D3D12_HEAP_TYPE_UPLOAD, metadata)))
            return false;
        std::vector<UINT> words(count);
        const auto increment = device->GetDescriptorHandleIncrementSize(hd.Type);
        scratch.resize(bindings.size());
        for (size_t i = 0; i < bindings.size(); ++i) {
            const auto& b = bindings[i];
            const UINT slot = (b.table ? private_width[0] : 0) + b.offset;
            const D3D12_CPU_DESCRIPTOR_HANDLE dest{shadow->GetCPUDescriptorHandleForHeapStart().ptr +
                                                   SIZE_T(slot) * increment};
            if (!b.is_buffer) {
                if (!b.canonical)
                    return false;
                device->CopyDescriptorsSimple(1, dest, {b.canonical}, hd.Type);
                words[slot] = 0;
                continue;
            }
            const auto& view = b.observation.view;
            words[slot] = b.metadata;
            if (!view.resource && !view.counter) {
                if (view.writable) {
                    D3D12_UNORDERED_ACCESS_VIEW_DESC null_uav{};
                    null_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                    null_uav.Buffer.NumElements = 1u;
                    if (b.expected_kind == 10u) {
                        null_uav.Format = (view.format != DXGI_FORMAT_UNKNOWN && view.format != DXGI_FORMAT_R32_TYPELESS)
                                              ? view.format
                                              : DXGI_FORMAT_R32_UINT;
                        words[slot] = xsx::BufferScalarTag(null_uav.Format);
                    } else {
                        null_uav.Format = DXGI_FORMAT_R32_TYPELESS;
                        null_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                        words[slot] = 0u;
                    }
                    device->CreateUnorderedAccessView(nullptr, nullptr, &null_uav, dest);
                } else {
                    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv{};
                    null_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    null_srv.Buffer.NumElements = 1u;
                    if (b.expected_kind == 10u) {
                        null_srv.Format = (view.format != DXGI_FORMAT_UNKNOWN && view.format != DXGI_FORMAT_R32_TYPELESS)
                                              ? view.format
                                              : DXGI_FORMAT_R32_UINT;
                        words[slot] = xsx::BufferScalarTag(null_srv.Format);
                    } else {
                        null_srv.Format = DXGI_FORMAT_R32_TYPELESS;
                        null_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                        words[slot] = 0u;
                    }
                    device->CreateShaderResourceView(nullptr, &null_srv, dest);
                }
                continue;
            }
            if (b.resource && !view.writable && IsMixed(b.resource.Get())) {
                auto srv = b.srv;
                if (srv.ViewDimension != D3D12_SRV_DIMENSION_BUFFER || (b.metadata & 0x3fffffffu) >= view.extent ||
                    FAILED(MakeBuffer(device, view.extent, D3D12_HEAP_TYPE_DEFAULT, scratch[i])))
                    return false;
                srv.Buffer.FirstElement = 0;
                device->CreateShaderResourceView(scratch[i].Get(), &srv, dest);
            } else if (b.canonical) {
                device->CopyDescriptorsSimple(1, dest, {b.canonical}, hd.Type);
            } else if (b.observation.direct && !view.writable &&
                       b.srv.ViewDimension == D3D12_SRV_DIMENSION_BUFFER) {
                device->CreateShaderResourceView(b.resource.Get(), &b.srv, dest);
            } else
                return false;
        }
        UINT* address{};
        D3D12_RANGE unread{};
        if (FAILED(metadata->Map(0, &unread, reinterpret_cast<void**>(&address))))
            return false;
        std::copy(words.begin(), words.end(), address);
        metadata->Unmap(0, nullptr);
        return true;
    }
    void Begin(ID3D12GraphicsCommandList* list, const NativeRootCapture& roots) {
        if (enhanced) {
            for (const auto& g : groups) {
                Transition(list, g.data.Get(), g.previous, D3D12_RESOURCE_STATE_COMMON);
                Enhanced(g, true);
            }
            return;
        }
        for (const auto& g : groups)
            Transition(list, g.data.Get(), g.previous, D3D12_RESOURCE_STATE_COPY_SOURCE);
        for (const auto& input : inputs) {
            if (!input.copy) continue;
            Transition(list, input.copy.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            if (input.stride == input.payload) {
                list->CopyBufferRegion(input.copy.Get(), 0, input.source.Get(), input.offset, input.CopiedBytes());
            } else {
                for (UINT i = 0; i < input.records; ++i) {
                    const UINT64 delta = UINT64(i) * input.stride;
                    list->CopyBufferRegion(input.copy.Get(), delta, input.source.Get(), input.offset + delta, input.payload);
                }
            }
            Transition(list, input.copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        }
        for (size_t i = 0; i < scratch.size(); ++i)
            if (scratch[i]) {
                const auto& b = bindings[i];
                Transition(list, scratch[i].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                const UINT64 prefix = b.metadata & 0x3fffffffu;
                // Keep the native RAW alignment without sampling physical bytes before the guest view.
                list->CopyBufferRegion(scratch[i].Get(), prefix, b.resource.Get(),
                                       b.observation.view.first + prefix, b.observation.view.extent - prefix);
                Transition(list, scratch[i].Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                           D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        for (const auto& g : groups)
            Transition(list, g.data.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                       g.ShaderState());
        if (!shadow) return;
        ID3D12DescriptorHeap* heaps[] = {shadow.Get(), roots.samplers};
        list->SetDescriptorHeaps(roots.samplers ? 2 : 1, heaps);
        const auto& cs = roots.compute;
        list->SetComputeRootSignature(cs.root);
        // Sampler descriptors keep their original heap. Resource tables refer to the equivalent private table.
        auto gpu = shadow->GetGPUDescriptorHandleForHeapStart().ptr;
        for (UINT i = 0; i < cs.tables.size(); ++i)
            if (cs.tables[i].sequence) {
                if (sampler_tables & (UINT64{1} << i))
                    list->SetComputeRootDescriptorTable(i, {cs.tables[i].value});
                else if (i < limits.size() && (limits[i] || private_width[i])) {
                    const auto compact = (i ? private_width[0] : 0);
                    list->SetComputeRootDescriptorTable(i, {gpu + UINT64(compact) * descriptor_increment});
                }
            }
        for (UINT i = 0; i < limits.size(); ++i)
            if (limits[i])
                list->SetComputeRoot32BitConstant(cs.bases_parameter, i ? private_width[0] : 0, i);
        list->SetComputeRootShaderResourceView(cs.metadata_parameter, metadata->GetGPUVirtualAddress());
    }
    std::array<UINT, 2> private_width{};
    UINT descriptor_increment{};
    UINT64 sampler_tables{};
    void End(ID3D12GraphicsCommandList* list, const NativeRootCapture& roots) {
        if (enhanced) {
            for (const auto& g : groups) {
                Enhanced(g, false);
                Transition(list, g.data.Get(), D3D12_RESOURCE_STATE_COMMON, g.previous);
            }
            return;
        }
        for (const auto& g : groups) {
            if (g.previous != g.ShaderState())
                Transition(list, g.data.Get(), g.ShaderState(), g.previous);
            else if (g.writes) {
                D3D12_RESOURCE_BARRIER barrier{};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = g.data.Get();
                list->ResourceBarrier(1, &barrier);
            }
        }
        for (const auto& r : scratch)
            if (r)
                Transition(list, r.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                           D3D12_RESOURCE_STATE_COMMON);
        for (const auto& input : inputs)
            if (input.copy)
                Transition(list, input.copy.Get(), D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COMMON);
        if (!shadow) return;
        ID3D12DescriptorHeap* heaps[] = {roots.resources, roots.samplers};
        list->SetDescriptorHeaps(roots.samplers ? 2 : 1, heaps);
        for (bool cs : {false, true}) {
            const auto& stage = cs ? roots.compute : roots.graphics;
            if (!stage.root)
                continue;
            if (cs)
                list->SetComputeRootSignature(stage.root);
            else
                list->SetGraphicsRootSignature(stage.root);
            for (UINT i = 0; i < stage.tables.size(); ++i)
                if (stage.tables[i].sequence) {
                    if (cs)
                        list->SetComputeRootDescriptorTable(i, {stage.tables[i].value});
                    else
                        list->SetGraphicsRootDescriptorTable(i, {stage.tables[i].value});
                }
        }
        const auto& cs = roots.compute;
        for (UINT i = 0; i < limits.size(); ++i)
            if (limits[i])
                list->SetComputeRoot32BitConstant(cs.bases_parameter, bases[i], i);
        list->SetComputeRootShaderResourceView(cs.metadata_parameter, cs.metadata.value);
    }
};
