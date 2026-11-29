#pragma once

namespace xsx::xgr {

// PKT-30 (RA C-06): the XAccessibility provider (QueryApiImpl 3E241977-…, IID D722B373-…). Slot offsets from the GDKX
// thunk library xgameruntime.lib: closed captions +0x18/+0x20, high contrast +0x28, speech to text +0x30/+0x38 and
// +0x88..+0xA0, speech synthesizer +0x40..+0x80 and +0xA8. The synthesizer speaks through the Windows speech API (SAPI).
// `fallback` fills the slots no API uses.
const void* const* GetXAccessibilityVtable(const void* const* fallback);

} // namespace xsx::xgr
