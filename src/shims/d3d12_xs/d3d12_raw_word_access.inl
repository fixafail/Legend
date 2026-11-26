// Included in the DXIL inspector's anonymous namespace. Only straight-line i32
// address expressions are accepted. Unrecognized expressions keep the full SRV.
struct RawWordExpressions {
    const std::map<UINT, Text>& defs;
    const std::map<UINT, Value>& known;
    const std::map<UINT, ComputeBufferAccess::Constant>& cbuffers;
    const std::set<UINT>& metadata_handles;

    Text Definition(UINT id) const {
        const auto it = defs.find(id);
        return it == defs.end() ? Text{} : it->second;
    }

    struct Load { UINT handle; HeapIndexToken address; UINT mask; };
    static bool ParseLoad(Text line, Load& load) {
        UINT alignment{};
        return Take(line, "call %dx.types.ResRet.i32 @dx.op.rawBufferLoad.i32(i32 139, %dx.types.Handle ") &&
            Operand(line, load.handle) && Take(line, ", i32 ") && ParseHeapIndexToken(line, load.address) &&
            Take(line, ", i32 undef, i8 ") && Number(line, load.mask) && load.mask && load.mask <= 15 &&
            Take(line, ", i32 ") && Number(line, alignment) && alignment >= 4 && line == ")";
    }

    bool Address(HeapIndexToken value, DescriptorAccess slot, ComputeBufferAccess::Read& read, UINT depth = 0) const {
        if (depth > 8) return false;
        if (!value.is_ssa) {
            if (value.value > UINT_MAX - read.displacement) return false;
            read.displacement += value.value;
            return true;
        }
        auto line = Definition(value.value);
        if (Take(line, "add ")) {
            Take(line, "nuw "); Take(line, "nsw ");
            HeapIndexToken a{}, b{};
            return Take(line, "i32 ") && ParseHeapIndexToken(line, a) && Take(line, ", ") &&
                ParseHeapIndexToken(line, b) && line.empty() && Address(a, slot, read, depth + 1) &&
                Address(b, slot, read, depth + 1);
        }
        UINT src{}, lane{};
        if (Take(line, "extractvalue %dx.types.CBufRet.i32 ")) {
            if (read.reg != UINT_MAX || !Operand(line, src) || !Take(line, ", ") ||
                !Number(line, lane) || lane > 3 || !line.empty()) return false;
            auto cb = Definition(src);
            UINT handle{}, row{};
            if (!Take(cb, "call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle ") ||
                !Operand(cb, handle) || !Take(cb, ", i32 ") || !Number(cb, row) || row >= 2 || cb != ")") return false;
            const auto found = cbuffers.find(handle);
            if (found == cbuffers.end() || found->second.reg == UINT_MAX) return false;
            read.reg = found->second.reg;
            read.space = found->second.space;
            read.word = row * 4 + lane;
            return true;
        }
        if (read.add_metadata || !Take(line, "extractvalue %dx.types.ResRet.i32 ") ||
            !Operand(line, src) || line != ", 0") return false;
        Load metadata{};
        if (!ParseLoad(Definition(src), metadata) || metadata.mask != 1 ||
            !metadata_handles.contains(metadata.handle) || !metadata.address.is_ssa) return false;
        auto offset = Definition(metadata.address.value);
        UINT index{};
        if (!Take(offset, "shl ") || !Take(offset, "i32 ") || !Operand(offset, index) || offset != ", 2") return false;
        const auto it = known.find(index);
        if (it == known.end() || it->second.kind != ValueKind::TableIndex ||
            it->second.index != slot.table || it->second.offset != slot.slot) return false;
        read.add_metadata = true;
        return true;
    }
};
