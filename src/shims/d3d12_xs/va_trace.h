#pragma once

namespace xsx::d3d {

// PKT-41 (DEC-221), diagnosis only: XSX_TRACE_VIRTUAL_ALLOC=1 attributes committed virtual memory to the module that
// asked for it. The imports of VirtualAlloc/VirtualAlloc2/VirtualAllocEx/VirtualFree/VirtualFreeEx (kernel32,
// kernelbase, api-ms-win-core-memory-*) and NtAllocateVirtualMemory/NtFreeVirtualMemory (ntdll) are rebound in every
// module loaded at the time of the call. Every 10 s the live committed bytes per calling module are logged, with the
// count of allocations of 1 MiB and more. Run #10ai: the title process grew to 56 GB private, ~35 GB of it in uniform
// 1028 KiB blocks that neither the port's allocation trace nor its GPU objects explain.
// Off unless set; call once after the native device exists (the driver is loaded then).
void InstallVirtualAllocTraceFromEnvironment() noexcept;

// Live tracked bytes attributed to the named module (0 when the trace is off or the module is not loaded).
unsigned long long VaTraceModuleLiveBytes(const wchar_t* module_name) noexcept;

}  // namespace xsx::d3d
