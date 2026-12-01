// PKT-54 (DEC-230): xsx_pso_preload builds the large compute pipelines of the compute catalog into the native
// pipeline library while the title is not running (see src/shims/d3d12_xs/d3d12_compute_catalog.h).
//
// Runs #10bn-#10bs: the world load waits serially at first binds of 2.4-4.1 MiB compute pipelines, 50-160 s each in
// the NVIDIA compiler on one core, and the title alone holds 30-34 GB of commit on a 32 GB machine; one such build
// adds 2-4.3 GB. Without the title the same builds run several at a time. The tool creates the port's device exactly
// as the title does (same Agility runtime, shader cache directory, compiler fingerprint and pipeline library), so the
// title's bind loads the stored pipeline.
//
// Usage: xsx_pso_preload [--parallel N] [--min-free-mb M]   (defaults: 4 builds, 6144 MB free memory per new build)
// Run it from build/bin like the launcher; XSX_SHADER_CACHE_DIR selects another cache directory, as for the title.

#include "shims/d3d12_xs/d3d12_xs_types.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
HRESULT WINAPI D3D12XboxCreateDevice(void* adapter, const void* creation_params, REFIID riid, void** pp_device);
HRESULT WINAPI D3D12ConfigureVirtualMemoryX(void* config);
}

int main(int argc, char** argv) {
    unsigned parallel = 4;
    unsigned min_free_mb = 6144;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--parallel") && i + 1 < argc) {
            parallel = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else if (!std::strcmp(argv[i], "--min-free-mb") && i + 1 < argc) {
            min_free_mb = static_cast<unsigned>(std::strtoul(argv[++i], nullptr, 10));
        } else {
            std::printf("Usage: xsx_pso_preload [--parallel N] [--min-free-mb M]\n");
            return 2;
        }
    }
    if (parallel == 0) parallel = 1;

    // Same device setup as the title's (and the d3d12 unit test's): virtual memory configuration, then the device.
    xsx::d3d::D3D12XBOX_VIRTUAL_MEMORY_CONFIGURATION vm_cfg{};
    vm_cfg.num_page_tables = 6u;
    if (FAILED(D3D12ConfigureVirtualMemoryX(&vm_cfg))) {
        std::fprintf(stderr, "[ERR] D3D12ConfigureVirtualMemoryX failed\n");
        return 1;
    }
    xsx::d3d::D3D12XBOX_CREATE_DEVICE_PARAMETERS dev_params{};
    dev_params.version = 0x20004u;
    dev_params.graphics_command_queue_ring_sz = 0x100000u;
    dev_params.max_frame_events = 0x20u;
    void* dev = nullptr;
    if (FAILED(D3D12XboxCreateDevice(nullptr, &dev_params, xsx::d3d::kIidID3D12Device11, &dev)) || !dev) {
        std::fprintf(stderr, "[ERR] D3D12XboxCreateDevice failed\n");
        return 1;
    }
    // IUnknown::QueryInterface is slot 0 of the device's vtable.
    using Qi = HRESULT(WINAPI*)(void*, REFIID, void**);
    const auto qi = (*reinterpret_cast<Qi**>(dev))[0];
    xsx::d3d::IXsxD3D12Diagnostics* diag = nullptr;
    if (FAILED(qi(dev, xsx::d3d::kIidXsxD3D12Diagnostics, reinterpret_cast<void**>(&diag))) || !diag) {
        std::fprintf(stderr, "[ERR] diagnostics interface unavailable\n");
        return 1;
    }

    std::printf("[INFO] Building the compute catalog: up to %u at a time, a new build with >= %u MB free memory\n",
                parallel, min_free_mb);
    xsx::d3d::XsxComputePreloadStats st{};
    const HRESULT hr = diag->PreloadComputeCatalog(parallel, min_free_mb, &st);
    if (FAILED(hr)) {
        std::fprintf(stderr, "[ERR] PreloadComputeCatalog failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 1;
    }
    std::printf("[INFO] shader cache: %ls\n", st.cache_dir);
    std::printf("[INFO] entries %u (malformed %u, other build %u, DXIL missing %u, DXIL differs %u)\n", st.entries,
                st.rejected, st.other_build, st.missing_dxil, st.dxil_mismatch);
    std::printf("[INFO] already in library %u, built %u, failed %u; build time %.1f s, wall %.1f s, lowest free %.1f GB\n",
                st.in_library, st.built, st.failed, st.build_seconds, st.wall_seconds, st.min_available_gb);
    std::printf("[INFO] pipeline library flushed to disk: %s\n", st.flushed ? "yes" : "NO");
    diag->Release();
    // Release the device too, so the pipeline library and the worker pool shut down before the process ends.
    using ReleaseFn = ULONG(WINAPI*)(void*);
    (*reinterpret_cast<ReleaseFn**>(dev))[2](dev);
    // PKT-54b (Codex): no entries, a failed build or a library that did not reach the disk is not a success.
    if (st.entries == 0u) {
        std::fprintf(stderr, "[ERR] the compute catalog is empty or missing (wrong cache directory?)\n");
        return 4;
    }
    if (!st.flushed) return 5;
    return st.failed ? 3 : 0;
}
