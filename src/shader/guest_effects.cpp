#include "shader/guest_effects.h"

#include "shader/dxbc_container.h"

#include <string_view>

namespace xsx::shader {

GuestMemoryWrites ClassifyGuestMemoryWrites(const std::vector<Rdna2Instruction>& code) {
    if (code.empty()) return GuestMemoryWrites::unknown;
    for (const auto& ins : code) {
        if (ins.encoding == InstEncoding::Unknown) return GuestMemoryWrites::unknown;
        const std::string_view name = ins.mnemonic;
        const bool store = name.find("store") != std::string_view::npos || name.find("atomic") != std::string_view::npos;
        switch (ins.encoding) {
            case InstEncoding::Mubuf:
            case InstEncoding::Mtbuf:
            case InstEncoding::Mimg:
            case InstEncoding::Global:
            case InstEncoding::Flat: // may address global memory
                if (store) return GuestMemoryWrites::writes;
                break;
            case InstEncoding::Ds: // GDS (bit 17) and global wave sync reach beyond the work group
                if ((ins.raw_words[0] >> 17) & 1u || name.starts_with("ds_gws")) return GuestMemoryWrites::writes;
                break;
            default:
                break;
        }
    }
    return GuestMemoryWrites::none;
}

GuestMemoryWrites ClassifyGuestMemoryWrites(const void* container, std::size_t size, ShaderStage stage) {
    ParsedShaderContainer parsed;
    if (!container || !size || !ParseShaderContainer(container, size, stage, parsed) || parsed.rdna2_words.empty())
        return GuestMemoryWrites::unknown;
    return ClassifyGuestMemoryWrites(DecodeRdna2Program(parsed.rdna2_words, parsed.is_wave32));
}

} // namespace xsx::shader
