#pragma once

namespace xsx::shader {

// Fuehrt das End-to-End-GPU-Orakel fuer Phase E (PKT-19) auf der RTX 4080 aus:
// - XboxRootSignature (lock-frei, HEAP_DIRECTLY_INDEXED, skalargenaue 32BitConstants, _xsx_root_tables)
// - Platzierte CBV_SRV_UAV- (70.000 Slots, tableBase = 68.000 > 65.535) & 16-Byte-SAMPLER-Heaps via XMemVirtualAlloc
// - Statische & dynamische Descriptor-Index-Aufloesung (>> 5 fuer T#/V#, >> 4 fuer S#), Sampler Slot 3 != Slot 0
// - StructuredBuffer idxen-Stride (16 B) & Compute USER_SGPR_COUNT + META kind=5 Bindless-Basis
// - MEM_WRITE_WATCH / GetWriteWatch (0 Dirty-Pages im Idle-Sync, genau 1 Dirty-Page bei Einzel-T#-Update)
bool TestPkt19DescriptorIndexAndWriteWatch();

} // namespace xsx::shader
