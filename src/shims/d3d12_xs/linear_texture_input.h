#pragma once

#include "shims/d3d12_xs/d3d12_untile_compute.h"
#include <atomic>
#include <memory>
#include <unordered_map>

namespace xsx::d3d {

// An explicitly row-major guest allocation sampled through an ordinary native
// texture. The producer can write its guest address without Map or Unmap.
struct LinearTextureSource {
    UINT64 address{};
    Gfx10MipDetileJobDesc upload{};
    std::atomic<bool> gpu_written{}, retired{};
    std::vector<std::byte> last_contents;
    struct Access {
        Microsoft::WRL::ComPtr<ID3D12Fence> fence;
        UINT64 value{};
        Microsoft::WRL::ComPtr<ID3D12CommandQueue> unsignaled_queue;
    };
    std::vector<Access> readers;
    Access producer;
};
struct LinearTextureRead {
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    std::shared_ptr<LinearTextureSource> source;
    bool writes = false;
    bool uploaded = false;
};
using LinearTextureUses = std::unordered_map<ID3D12Resource*, LinearTextureRead>;
void IncludeLinearTexture(LinearTextureUses& uses, const LinearTextureRead& use);
void FinishLinearTextureUses(LinearTextureUses& uses, ID3D12Fence* fence, UINT64 value, ID3D12CommandQueue* unsignaled_queue);
bool LinearTextureInputsEnabled() noexcept;
std::shared_ptr<LinearTextureSource> MakeLinearTextureSource(UINT64 address, const D3D12_RESOURCE_DESC& desc,
                                                            UINT layout, UINT guest_flags);
HRESULT PrepareLinearTextureReads(ID3D12Device* device, ID3D12CommandQueue* queue, ID3D12Fence* fence,
    LinearTextureUses& reads, D3D12Gfx10Detiler& uploader, std::vector<std::byte>& scratch);
} // namespace xsx::d3d
