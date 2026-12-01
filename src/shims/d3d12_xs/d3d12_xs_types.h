#pragma once

#include <d3d12.h>
#include <windows.h>

#include <cstddef>
#include <cstdint>

namespace xsx::d3d {

// Interne Diagnose- & Interop-GUID (ueber ID3D12Device::QueryInterface zugaenglich,
// damit d3d12_xs.def exakt auf den 4 konsoleneigenen Exporten bleibt).
// {9E5B2A10-4D37-4982-8B1E-3F7A9C120001}
inline constexpr GUID kIidXsxD3D12Diagnostics = {
    0x9E5B2A10u, 0x4D37u, 0x4982u, {0x8Bu, 0x1Eu, 0x3Fu, 0x7Au, 0x9Cu, 0x12u, 0x00u, 0x01u}};

// Standard/Xbox D3D12 Interface-GUIDs aus game_scarlett_master.exe (.rdata 0x1461E0618..)
inline constexpr GUID kIidIUnknown = {
    0x00000000u, 0x0000u, 0x0000u, {0xC0u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x46u}};
inline constexpr GUID kIidID3D12Device = {
    0x189819F1u, 0x1DB6u, 0x4B57u, {0xBEu, 0x54u, 0x18u, 0x21u, 0x33u, 0x9Bu, 0x85u, 0xF7u}};
inline constexpr GUID kIidID3D12Device11 = {
    0x5405C344u, 0xD457u, 0x444Eu, {0xB4u, 0xDDu, 0x23u, 0x66u, 0xE4u, 0x5Au, 0xEEu, 0x39u}};
inline constexpr GUID kIidID3D12CommandQueue = {
    0x0EC870A6u, 0x5D7Eu, 0x4C22u, {0x8Cu, 0xFCu, 0x5Bu, 0xAAu, 0xE0u, 0x76u, 0x16u, 0xEDu}};
inline constexpr GUID kIidID3D12DescriptorHeap = {
    0x8EFB471Du, 0x616Cu, 0x4F49u, {0x90u, 0xF7u, 0x12u, 0x7Bu, 0xB7u, 0x63u, 0xFAu, 0x51u}};
inline constexpr GUID kIidID3D12Resource = {
    0x696442BEu, 0xA72Eu, 0x4059u, {0xBCu, 0x79u, 0x5Bu, 0x5Cu, 0x98u, 0x04u, 0x0Fu, 0x0Bu}};
inline constexpr GUID kIidID3D12GraphicsCommandList = {
    0x5B160D0Fu, 0xAC1Bu, 0x4185u, {0x8Bu, 0xA8u, 0xB3u, 0xAEu, 0x42u, 0xA5u, 0xA4u, 0x55u}};
inline constexpr GUID kIidID3D12PipelineState = {
    0x765A30F3u, 0xF624u, 0x4C6Fu, {0xA8u, 0x28u, 0xACu, 0xE9u, 0x48u, 0x62u, 0x24u, 0x45u}};
inline constexpr GUID kIidID3D12XboxReserved = {
    0xC3827890u, 0x4024u, 0x474Cu, {0x98u, 0xCFu, 0x64u, 0x5Bu, 0x51u, 0xDCu, 0x48u, 0x74u}};

#pragma pack(push, 8)
struct D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION {
    std::uint32_t flags;
    std::uint32_t num_page_tables;
    std::uint64_t reserved[3];
};
static_assert(sizeof(D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION) == 32,
              "D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION must be 32 bytes");

struct D3D12XBOX_CREATE_DEVICE_PARAMETERS {
    std::uint32_t version;                         // +0x00 (0x20004 in GTA6)
    std::uint32_t process_debug_flags;             // +0x04
    std::uint32_t graphics_command_queue_ring_sz;  // +0x08 (0x100000 in GTA6)
    std::uint32_t graphics_scratch_memory_sz;      // +0x0C
    void* process_debug_delegate;                  // +0x10
    std::uint32_t compute_scratch_memory_sz;       // +0x18
    std::uint32_t flags;                           // +0x1C
    std::uint32_t disable_dx_validation;           // +0x20
    std::uint32_t suspend_policy;                  // +0x24
    std::uint32_t auto_depth_compress;             // +0x28
    std::uint32_t reserved2C;                      // +0x2C
    std::uint64_t reserved30;                      // +0x30
    std::uint32_t reserved38;                      // +0x38
    std::uint32_t max_frame_events;                // +0x3C (0x20 in GTA6)
};
static_assert(sizeof(D3D12XBOX_CREATE_DEVICE_PARAMETERS) == 64,
              "D3D12XBOX_CREATE_DEVICE_PARAMETERS must be 64 bytes");

struct D3D12XBOX_COMMAND_QUEUE_DESC {
    std::uint32_t type;        // +0x00 (D3D12_COMMAND_LIST_TYPE)
    std::int32_t priority;     // +0x04
    std::uint32_t flags;       // +0x08
    std::uint32_t node_mask;   // +0x0C
};

// CreateCommandListX (device slot 73). Flags 0x2 and 0x4 only steer the console's kickoffs and
// indirect-buffer chaining. game_scarlett_master.exe passes {2, 2, 1, 0}.
struct D3D12XBOX_COMMAND_LIST_DESC {
    std::uint32_t type;                         // +0x00 D3D12_COMMAND_LIST_TYPE
    std::uint32_t flags;                        // +0x04
    std::uint32_t node_mask;                    // +0x08
    std::uint32_t resource_barrier_batch_size;  // +0x0C
};
static_assert(sizeof(D3D12XBOX_COMMAND_LIST_DESC) == 16);
static_assert(offsetof(D3D12XBOX_COMMAND_LIST_DESC, flags) == 4 && offsetof(D3D12XBOX_COMMAND_LIST_DESC, node_mask) == 8);

struct D3D12XBOX_PRESENT_PLANE_PARAMETERS {
    std::uint64_t token;        // +0x00
    std::uint32_t resource_count; // +0x08
    std::uint32_t reserved0C;   // +0x0C
    void* const* pp_resources;  // +0x10
    const RECT* source_rect;    // +0x18
    const RECT* dest_rect;      // +0x20
    std::uint32_t color_space;  // +0x28
    std::uint32_t flags;        // +0x2C
    std::uint64_t reserved30[3]; // +0x30..+0x47 -> 72 bytes
};
#pragma pack(pop)

struct XsxD3D12Telemetry {
    std::uint64_t present_count;
    std::uint64_t wait_frame_token;
    std::uint64_t execute_count;
    std::uint64_t placed_resource_x_count;
    std::uint64_t compute_untile_count;
    std::uint64_t shaders_recompiled;
    std::uint64_t shader_cache_hits;
    std::uint64_t native_pso_count;
    std::uint64_t dxr_build_calls;
    std::uint64_t dxr_dispatch_rays_calls;
    std::uint64_t vrs_calls;
    std::uint64_t mesh_dispatch_calls;
    std::uint64_t sampler_feedback_views;
    // Slots 73/74: waits that memory or the queue's own pending write settled at submission,
    // waits left to the watcher, and those the watcher released.
    std::uint64_t value_wait_immediate;
    std::uint64_t value_wait_fifo;
    std::uint64_t value_wait_tickets;
    std::uint64_t value_wait_satisfied;
    // DEC-200: argument records the GPU rewrote, and the slabs that hold them.
    std::uint64_t indirect_records_rewritten;
    std::uint64_t indirect_record_slab_bytes;
    bool using_warp;
    bool has_swap_chain;
};

struct XsxPlacedHeapWatchTelemetry {
    std::uint64_t registered_heaps;
    std::uint64_t write_watch_capable_heaps;
    std::uint64_t sync_calls;
    std::uint64_t idle_fast_exits;
    std::uint64_t dirty_pages_observed;
    std::uint64_t fallback_scans;
    std::uint64_t descriptors_materialized;
};

struct XsxAsyncPsoTelemetry {
    std::uint64_t plib_hits;
    std::uint64_t plib_stores;
    std::uint64_t plib_flushes;
    std::uint64_t plib_corrupt_resets;
    std::uint64_t async_queued;
    std::uint64_t async_completed;
    std::uint64_t single_flight_hits;
};

struct XsxDetilerScratchTelemetry {
    std::uint64_t live_bytes;
    std::uint64_t peak_live_bytes;
    std::uint64_t live_pages;
    std::uint64_t peak_live_pages;
    std::uint64_t created_pages;
};

// PKT-54 (DEC-230): result of IXsxD3D12Diagnostics::PreloadComputeCatalog.
struct XsxComputePreloadStats {
    std::uint32_t entries = 0;          // well-formed catalog entries
    std::uint32_t rejected = 0;         // malformed catalog files
    std::uint32_t other_build = 0;      // written by another compiler fingerprint (skipped)
    std::uint32_t missing_dxil = 0;     // DXIL no longer in the stage-1 shader cache
    std::uint32_t dxil_mismatch = 0;    // DXIL size or SHA-256 differs from the entry
    std::uint32_t in_library = 0;       // already in the pipeline library
    std::uint32_t built = 0;            // built and stored in the pipeline library
    std::uint32_t failed = 0;           // root signature or pipeline creation failed
    double build_seconds = 0.0;         // sum of the native build times
    double wall_seconds = 0.0;
    double min_available_gb = 0.0;      // lowest free physical memory seen before or after a build
    bool flushed = false;               // the pipeline library reached the disk
    wchar_t cache_dir[260] = {};        // shader cache directory the catalog and library came from
};

struct IXsxD3D12Diagnostics : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE BindSwapChainWindow(HWND hwnd,
                                                            std::uint32_t width,
                                                            std::uint32_t height) = 0;
    virtual HRESULT STDMETHODCALLTYPE ComputeUntile2D(ID3D12CommandQueue* xbox_or_native_queue,
                                                      const void* tiled_src_bytes,
                                                      std::size_t tiled_src_size,
                                                      std::uint32_t elem_width,
                                                      std::uint32_t elem_height,
                                                      std::uint32_t bytes_per_element,
                                                      std::uint32_t dst_row_pitch,
                                                      void* linear_dst_out,
                                                      std::size_t linear_dst_size) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetTelemetry(XsxD3D12Telemetry* out) = 0;
    virtual ID3D12Device* STDMETHODCALLTYPE GetNativeDevice() = 0;
    virtual ID3D12GraphicsCommandList* STDMETHODCALLTYPE UnwrapCommandListNative(void* cmd_list) = 0;
    virtual ID3D12Resource* STDMETHODCALLTYPE UnwrapResourceNative(void* resource) = 0;
    virtual D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE TranslateGpuVirtualAddress(D3D12_GPU_VIRTUAL_ADDRESS va) = 0;
    virtual ID3D12Resource* STDMETHODCALLTYPE ResolveResourceFromGpuVa(D3D12_GPU_VIRTUAL_ADDRESS va,
                                                                       std::uint64_t* byte_offset_out) = 0;
    virtual void STDMETHODCALLTYPE SetAllowGameRootSignatures(bool allow) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPlacedHeapWatchTelemetry(XsxPlacedHeapWatchTelemetry* out) = 0;
    virtual void STDMETHODCALLTYPE ResetPlacedHeapWatchTelemetry() = 0;
    virtual void STDMETHODCALLTYPE SetPsoAllowlistStage(int stage) = 0;
    virtual HRESULT STDMETHODCALLTYPE CaptureTextureToBmp(void* xbox_or_native_tex,
                                                          const char* bmp_path,
                                                          std::uint64_t* out_non_black_pixels) = 0;
    virtual void STDMETHODCALLTYPE SetForceAsyncPsoMode(bool force_async) = 0;
    virtual void STDMETHODCALLTYPE WaitForAsyncPsoIdle() = 0;
    virtual BOOL STDMETHODCALLTYPE FlushPipelineLibrary() = 0;
    virtual HRESULT STDMETHODCALLTYPE GetAsyncPsoTelemetry(XsxAsyncPsoTelemetry* out) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDetilerScratchTelemetry(XsxDetilerScratchTelemetry* out) = 0;
    virtual void STDMETHODCALLTYPE ResetDetilerScratchPeakTelemetry() = 0;
    virtual void STDMETHODCALLTYPE SetComputeAliasModeOverride(int mode) = 0;
    // Method name and abi::SlotKind of a guest vtable slot (iface is an abi::Interface).
    virtual HRESULT STDMETHODCALLTYPE DescribeAbiSlot(UINT iface, UINT slot, const char** method, UINT* kind) = 0;
    // Legacy state an open command list tracks for one subresource of a resource.
    virtual HRESULT STDMETHODCALLTYPE GetTrackedResourceState(void* cmd_list, void* resource, UINT subresource,
                                                              UINT* state) = 0;
    // The placed texture that currently owns a guest address (the newest activated alias there).
    virtual HRESULT STDMETHODCALLTYPE GetPlacedTextureOwnerByVa(UINT64 va, void** owner) = 0;
    // Called on the thread that creates the buffer of a guest-VA base, before its driver calls
    // and without device locks held; nullptr removes the hook.
    virtual void STDMETHODCALLTYPE SetGuestBackingCreateHook(void (*hook)(void* context, UINT64 base), void* context) = 0;
    // Test-only: the unified upload queue waits for fence >= value before each copy (DEC-199b); nullptr ends it.
    virtual void STDMETHODCALLTYPE SetUnifiedUploadHold(ID3D12Fence* fence, UINT64 value) = 0;
    // The native queue of a title queue (no reference added), e.g. to check that it does not wait (DEC-199a).
    virtual ID3D12CommandQueue* STDMETHODCALLTYPE UnwrapCommandQueueNative(void* queue) = 0;
    // PKT-27: how a title GPU address resolves for a host binding. kind: 0 null, 1 native, 2 CPU input, 3 unresolved;
    // reason: 0 none, 1 under a GPU-written texture, 2 not committed, 3 not readable for staging.
    virtual HRESULT STDMETHODCALLTYPE ResolveTitleAddress(UINT64 va, UINT* kind, UINT* reason, UINT64* native) = 0;
    // PKT-33 (RA K-04): what a translated shader finds for a title address in _xsx_va_dir, read from the published
    // directory exactly as Rdna2_VaDirResolve does. S_FALSE when nothing holds the address.
    virtual HRESULT STDMETHODCALLTYPE ResolveVaDirAddress(UINT64 va, UINT* srv_slot, UINT* uav_slot, UINT* byte_offset,
                                                          UINT* perm) = 0;
    // PKT-33 (RA N-01): logs the pending shader safety-net records; returns the number recorded so far.
    virtual UINT STDMETHODCALLTYPE DrainShaderNetReports() = 0;
    // AUD-31 (A31-01): the next `count` pipeline builds throw inside the build, as an allocation or compiler failure
    // would; the build must fail and be counted (pso_build_exceptions) instead of ending the process.
    virtual void STDMETHODCALLTYPE InjectPsoBuildFaults(UINT count) = 0;
    // PKT-54 (DEC-230): builds the compute catalog entries of this compiler build that are missing from the pipeline
    // library, up to `parallel` at a time, a new one only while at least `min_available_mb` of physical memory is
    // free; then flushes the library. Meant for a process without the title (xsx_pso_preload).
    virtual HRESULT STDMETHODCALLTYPE PreloadComputeCatalog(UINT parallel, UINT min_available_mb,
                                                            XsxComputePreloadStats* out) = 0;
};

} // namespace xsx::d3d
