// The layer's use of D3D12 Memory Allocator (D3D12MemAlloc.h, D3D12MemAlloc.cpp: AMD's, v3.3.0, as
// released; LICENSE.txt, NOTICES.txt), as C functions for `larp_gpu::texheap`.
//
// A texture is placed in a piece of a heap of one of three pools of the allocator's: by what the heap
// may hold (textures that are targets, and those that are not: as the lowest heap tier wants them),
// and the textures placed on 4 KiB apart from the others (below).
// The pools have a fixed heap size. That is what keeps the allocator's own budget rule out: in its
// default pools, and in a pool that sizes its heaps itself, an allocation made while the process is
// over the system's budget gets a heap of its own before the heaps there are looked at
// (`CalcAllocationParams`, `AllocateMemory`), so their free space is never taken again and every
// texture is a heap. A pool with a fixed heap size has no such path. Whether a pool may make a heap
// is the caller's word (`grow`).
//
// A small texture is placed on 4 KiB where the host allows it (`on_4k`): at the default alignment
// every texture takes a multiple of 64 KiB, and most streamed textures are smaller than that. The
// allocator asks for it only on its own `CreateResource` path, which would own the texture; here
// the caller's `AllocateMemory` is given the sizes the device answers. These textures have heaps of
// their own: tens of thousands of pieces of a few KiB, taken and given back among pieces of
// megabytes, leave free space in which no large texture fits, and a heap is then made for one with
// hundreds of megabytes free (a drive as a Series S: 12 heaps made so with 600 to 870 MB free).
//
// The piece is the texture's private data, so it goes back to the allocator when the host destroys
// the texture, whoever held it last.
// Streaming and allocation work adapted from fixafail/Razor a64bf95 + a63a53d (GPL-3.0-or-later).
#include "D3D12MemAlloc.h"

#include <cstddef>
#include <cstdint>
#include <new>
#include <memory>
#include <unordered_map>

// {5C2E8E1B-93F4-4B0C-A6D1-3E7F0B2A9C44}
static const GUID PIECE = { 0x5c2e8e1b, 0x93f4, 0x4b0c, { 0xa6, 0xd1, 0x3e, 0x7f, 0x0b, 0x2a, 0x9c, 0x44 } };

// Maximum entries retained in the per-allocator `GetResourceAllocationInfo`
// cache so streaming churn stays bounded (<256 KiB) while eliminating repeated
// driver queries for identical texture descriptions (`RZ-MEM-05`).
static const size_t INFO_CACHE_MAX = 4096;

struct AllocInfoKey {
    UINT32 dimension;
    UINT32 format;
    UINT32 flags;
    UINT32 layout;
    UINT64 width;
    UINT32 height;
    UINT16 depth_or_array;
    UINT16 mip_levels;
    UINT32 sample_count;
    UINT32 sample_quality;
    UINT64 alignment;

    bool operator==(const AllocInfoKey& o) const {
        return dimension == o.dimension && format == o.format && flags == o.flags && layout == o.layout &&
               width == o.width && height == o.height && depth_or_array == o.depth_or_array &&
               mip_levels == o.mip_levels && sample_count == o.sample_count &&
               sample_quality == o.sample_quality && alignment == o.alignment;
    }
};

struct AllocInfoKeyHash {
    size_t operator()(const AllocInfoKey& k) const noexcept {
        uint64_t h = 0xcbf29ce484222325ULL;
        auto mix = [&](uint64_t v) {
            h ^= v;
            h *= 0x100000001b3ULL;
        };
        mix((static_cast<uint64_t>(k.dimension) << 32) | k.format);
        mix((static_cast<uint64_t>(k.flags) << 32) | k.layout);
        mix(k.width);
        mix((static_cast<uint64_t>(k.height) << 32) | (static_cast<uint64_t>(k.depth_or_array) << 16) | k.mip_levels);
        mix((static_cast<uint64_t>(k.sample_count) << 32) | k.sample_quality);
        mix(k.alignment);
        return static_cast<size_t>(h ^ (h >> 33));
    }
};

struct SrwSharedGuard {
    SRWLOCK* lock;
    explicit SrwSharedGuard(SRWLOCK* l) : lock(l) { AcquireSRWLockShared(lock); }
    ~SrwSharedGuard() { ReleaseSRWLockShared(lock); }
    SrwSharedGuard(const SrwSharedGuard&) = delete;
    SrwSharedGuard& operator=(const SrwSharedGuard&) = delete;
};

struct SrwExclusiveGuard {
    SRWLOCK* lock;
    explicit SrwExclusiveGuard(SRWLOCK* l) : lock(l) { AcquireSRWLockExclusive(lock); }
    ~SrwExclusiveGuard() { ReleaseSRWLockExclusive(lock); }
    SrwExclusiveGuard(const SrwExclusiveGuard&) = delete;
    SrwExclusiveGuard& operator=(const SrwExclusiveGuard&) = delete;
};

// Prevents any C++ exception (`std::bad_alloc` or allocator internals) from
// unwinding across the `extern "C"` Rust FFI boundary (`RZ-MEM-05`).
template <typename Fn>
static HRESULT guarded(Fn&& fn) noexcept {
    try {
        return fn();
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

struct Heaps {
    ~Heaps() noexcept {
        for (auto* pool : pools)
            if (pool) pool->Release();
        if (allocator) allocator->Release();
    }
    D3D12MA::Allocator* allocator = nullptr;
    // Five size-segregated pools so small/medium streaming churn never fragments
    // or contends with multi-megabyte textures or RT/DS targets:
    // [0] 4 KiB-aligned tiny non-RT textures (<= 128 KiB, 8 MiB blocks)
    // [1] RT/DS targets (`block` = 32/64 MiB)
    // [2] Medium non-RT textures (<= 1 MiB, 16 MiB blocks)
    // [3] Large non-RT textures (1 MiB < size <= 4 MiB, 32 MiB blocks)
    // [4] XLarge non-RT textures (> 4 MiB, `block` = 32/64 MiB)
    D3D12MA::Pool* pools[5] = {};
    UINT64 block = 0;
    SRWLOCK info_lock = SRWLOCK_INIT;
    std::unordered_map<AllocInfoKey, D3D12_RESOURCE_ALLOCATION_INFO, AllocInfoKeyHash> info_cache;
};

static D3D12_HEAP_FLAGS holds(int target) {
    return target ? D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES : D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
}

static UINT64 min_u64(UINT64 a, UINT64 b) {
    return a < b ? a : b;
}

// The allocator and its five size-segregated pools (`block` is 32 MiB on <10 GiB GPUs, 64 MiB otherwise).
extern "C" HRESULT larp_d3d12ma_create(ID3D12Device* device, IDXGIAdapter* adapter, UINT64 block, Heaps** heaps) {
    return guarded([&]() -> HRESULT {
        *heaps = nullptr;
        std::unique_ptr<Heaps> made(new (std::nothrow) Heaps());
        if (!made) return E_OUTOFMEMORY;
        made->block = block;
        InitializeSRWLock(&made->info_lock);
        D3D12MA::ALLOCATOR_DESC desc = {};
        desc.pDevice = device;
        desc.pAdapter = adapter;
        // A heap is not zeroed at its making: a piece holds what the texture before it held anyway.
        desc.Flags = D3D12MA::ALLOCATOR_FLAG_DEFAULT_POOLS_NOT_ZEROED;
        HRESULT hr = D3D12MA::CreateAllocator(&desc, &made->allocator);
        const UINT64 pool_blocks[5] = {
            min_u64(block, 8ULL << 20),   // [0] 4K-aligned tiny (<= 128 KiB)
            block,                         // [1] RT/DS targets
            min_u64(block, 16ULL << 20),  // [2] Medium non-RT (<= 1 MiB)
            min_u64(block, 32ULL << 20),  // [3] Large non-RT (1..4 MiB)
            block,                         // [4] XLarge non-RT (> 4 MiB)
        };
        for (int i = 0; SUCCEEDED(hr) && i < 5; ++i) {
            D3D12MA::POOL_DESC pool = {};
            pool.Flags = D3D12MA_RECOMMENDED_POOL_FLAGS;
            pool.HeapProperties.Type = D3D12_HEAP_TYPE_DEFAULT;
            pool.HeapFlags = holds(i == 1) | D3D12MA_RECOMMENDED_HEAP_FLAGS;
            pool.BlockSize = pool_blocks[i];
            hr = made->allocator->CreatePool(&pool, &made->pools[i]);
        }
        if (FAILED(hr)) return hr;
        *heaps = made.release();
        return S_OK;
    });
}

// The most a texture takes at the default alignment for the small alignment to be asked for it.
// The host allows 4 KiB for a texture whose most detailed level is 64 KiB at most, and such a
// texture with all its levels takes under 128 KiB; the device says whether one asked is allowed.
static const UINT64 SMALL_MOST = 128 << 10;

// DirectX-Headers exposes the COM return buffer explicitly on Windows GNU.
static D3D12_RESOURCE_ALLOCATION_INFO raw_allocation_info(ID3D12Device* device, const D3D12_RESOURCE_DESC* desc) {
#if defined(_MSC_VER) || !defined(_WIN32)
    return device->GetResourceAllocationInfo(0, 1, desc);
#else
    D3D12_RESOURCE_ALLOCATION_INFO info;
    return *device->GetResourceAllocationInfo(&info, 0, 1, desc);
#endif
}

static D3D12_RESOURCE_ALLOCATION_INFO allocation_info(Heaps* heaps, ID3D12Device* device,
                                                      const D3D12_RESOURCE_DESC* desc) {
    const AllocInfoKey key = {
        static_cast<UINT32>(desc->Dimension),
        static_cast<UINT32>(desc->Format),
        static_cast<UINT32>(desc->Flags),
        static_cast<UINT32>(desc->Layout),
        desc->Width,
        desc->Height,
        desc->DepthOrArraySize,
        desc->MipLevels,
        desc->SampleDesc.Count,
        desc->SampleDesc.Quality,
        desc->Alignment,
    };
    {
        SrwSharedGuard guard(&heaps->info_lock);
        const auto& cache = heaps->info_cache;
        auto it = cache.find(key);
        if (it != cache.end()) {
            return it->second;
        }
    }
    const D3D12_RESOURCE_ALLOCATION_INFO info = raw_allocation_info(device, desc);
    if (info.SizeInBytes != UINT64_MAX) {
        try {
            SrwExclusiveGuard guard(&heaps->info_lock);
            if (heaps->info_cache.size() >= INFO_CACHE_MAX) {
                heaps->info_cache.clear();
            }
            heaps->info_cache.emplace(key, info);
        } catch (const std::bad_alloc&) {
            // Cache insertion is strictly an optimization; return the valid info.
        }
    }
    return info;
}

// What `desc` takes placed on 4 KiB, where that is allowed and is less than `whole` (what it takes
// at the default alignment): `desc` then names that alignment, as the placed texture's description
// must. Not for a target (the host allows those only the default) nor a texture of several samples.
// A host that cannot place on 4 KiB answers with the default alignment, with a size made larger so
// that it can align the texture itself (vkd3d-proton, where the driver wants more), or with no
// size: each leaves `desc` as it was.
static bool on_4k(Heaps* heaps, ID3D12Device* device, D3D12_RESOURCE_DESC* desc,
                  D3D12_RESOURCE_ALLOCATION_INFO* whole) {
    if (whole->SizeInBytes > SMALL_MOST || desc->Alignment != 0 || desc->SampleDesc.Count != 1 ||
        desc->Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN || desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ||
        (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)))
        return false;
    desc->Alignment = D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT;
    const D3D12_RESOURCE_ALLOCATION_INFO on = allocation_info(heaps, device, desc);
    if (on.SizeInBytes != UINT64_MAX && on.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        on.SizeInBytes < whole->SizeInBytes) {
        *whole = on;
        return true;
    }
    desc->Alignment = 0;
    return false;
}

// A texture of `desc` in `state`, placed in a piece of `info`'s size and alignment (what the device
// answered for `desc`) of a heap, of the pool of the textures on 4 KiB with `on_small`; `how` as
// `larp_d3d12ma_texture`'s, without the 4.
static HRESULT place(Heaps* heaps, ID3D12Device* device, const D3D12_RESOURCE_DESC* desc,
                     const D3D12_RESOURCE_ALLOCATION_INFO* info, bool on_small, D3D12_RESOURCE_STATES state, BOOL grow,
                     ID3D12Resource** texture, UINT32* how) {
    *texture = nullptr;
    *how = 0;
    const int target = (desc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) != 0;
    D3D12MA::Allocation* piece = nullptr;
    HRESULT hr;
    if (info->SizeInBytes > heaps->block) {
        D3D12MA::ALLOCATION_DESC own = {};
        own.HeapType = D3D12_HEAP_TYPE_DEFAULT;
        own.ExtraHeapFlags = holds(target);
        own.Flags = D3D12MA::ALLOCATION_FLAG_COMMITTED;
        hr = heaps->allocator->AllocateMemory(&own, info, &piece);
        *how = 2;
    } else {
        int pool_idx;
        if (target) {
            pool_idx = 1;
        } else if (on_small) {
            pool_idx = 0;
        } else if (info->SizeInBytes <= (1ULL << 20)) {
            pool_idx = 2;
        } else if (info->SizeInBytes <= (4ULL << 20)) {
            pool_idx = 3;
        } else {
            pool_idx = 4;
        }
        const D3D12MA::ALLOCATION_FLAGS strat =
            target ? D3D12MA::ALLOCATION_FLAG_NONE : D3D12MA::ALLOCATION_FLAG_STRATEGY_MIN_MEMORY;
        D3D12MA::ALLOCATION_DESC in = {};
        in.CustomPool = heaps->pools[pool_idx];
        in.Flags = strat | (grow ? D3D12MA::ALLOCATION_FLAG_NONE : D3D12MA::ALLOCATION_FLAG_NEVER_ALLOCATE);
        hr = heaps->allocator->AllocateMemory(&in, info, &piece);
        if (FAILED(hr) && !grow) {
            in.Flags = strat;
            hr = heaps->allocator->AllocateMemory(&in, info, &piece);
            *how = 1;
        }
    }
    if (FAILED(hr)) return hr;
    hr = device->CreatePlacedResource(piece->GetHeap(), piece->GetOffset(), desc, state, nullptr, IID_PPV_ARGS(texture));
    if (SUCCEEDED(hr)) hr = (*texture)->SetPrivateDataInterface(PIECE, piece);
    // The texture holds the piece now; where it does not, this gives the piece back.
    piece->Release();
    if (FAILED(hr) && *texture) {
        (*texture)->Release();
        *texture = nullptr;
    }
    return hr;
}

// A texture of `asked` in `state`, placed in a piece of a heap; `bytes` is the piece's size. With
// `grow` its pool may make a heap for it; without, it is placed in the heaps there are, and only
// where none has room is a heap made all the same (`how` 1: the texture is needed). A texture
// larger than a heap gets a heap of its own (`how` 2). `how` has 4 added for a texture placed on
// 4 KiB, and `saved` is what that took less than the default alignment would have. A texture the
// device said it places on 4 KiB and then does not is placed at the default alignment.
extern "C" HRESULT larp_d3d12ma_texture(Heaps* heaps, ID3D12Device* device, const D3D12_RESOURCE_DESC* asked,
                                           D3D12_RESOURCE_STATES state, BOOL grow, ID3D12Resource** texture,
                                           UINT64* bytes, UINT32* how, UINT64* saved) {
    return guarded([&]() -> HRESULT {
        *texture = nullptr;
        *bytes = 0;
        *how = 0;
        *saved = 0;
        D3D12_RESOURCE_DESC desc = *asked;
        const D3D12_RESOURCE_ALLOCATION_INFO whole = allocation_info(heaps, device, &desc);
        if (whole.SizeInBytes == UINT64_MAX) return E_INVALIDARG;
        D3D12_RESOURCE_ALLOCATION_INFO info = whole;
        if (on_4k(heaps, device, &desc, &info)) {
            *bytes = info.SizeInBytes;
            if (SUCCEEDED(place(heaps, device, &desc, &info, true, state, grow, texture, how))) {
                *how += 4;
                *saved = whole.SizeInBytes - info.SizeInBytes;
                return S_OK;
            }
            desc.Alignment = 0;
        }
        *bytes = whole.SizeInBytes;
        return place(heaps, device, &desc, &whole, false, state, grow, texture, how);
    });
}

// The bytes of the allocator's heaps of the card's own memory, and those of them in pieces taken (the
// allocator's own counts; no pass over its heaps).
extern "C" HRESULT larp_d3d12ma_bytes(Heaps* heaps, UINT64* all, UINT64* taken) {
    *all = 0;
    *taken = 0;
    return guarded([&]() -> HRESULT {
        D3D12MA::Budget own = {};
        heaps->allocator->GetBudget(&own, nullptr);
        *all = own.Stats.BlockBytes;
        *taken = own.Stats.AllocationBytes;
        return S_OK;
    });
}

// The pools' heaps: their count and bytes (a pass over them, for a line said now and then). What
// `larp_d3d12ma_bytes` counts beyond these bytes is in heaps of one texture.
extern "C" HRESULT larp_d3d12ma_blocks(Heaps* heaps, UINT64* count, UINT64* bytes) {
    *count = 0;
    *bytes = 0;
    return guarded([&]() -> HRESULT {
        for (D3D12MA::Pool* pool : heaps->pools) {
            D3D12MA::Statistics s = {};
            pool->GetStatistics(&s);
            *count += s.BlockCount;
            *bytes += s.BlockBytes;
        }
        return S_OK;
    });
}
