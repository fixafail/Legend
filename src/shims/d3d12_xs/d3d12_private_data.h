#pragma once

#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

namespace xsx::d3d {

// PKT-30 (RA R-04): ID3D12Object private data for a wrapper without a native object to forward to (a pipeline state
// whose native object may still be compiling). Semantics of ID3D12Object::Get/SetPrivateData(Interface): a missing
// entry is DXGI_ERROR_NOT_FOUND, a size query without data returns the size, a short buffer is DXGI_ERROR_MORE_DATA,
// Set with no data removes the entry, an interface entry holds a reference and Get returns it with one more.
class GuestPrivateData {
public:
    HRESULT Get(REFGUID guid, UINT* size, void* data) const {
        if (!size) return E_INVALIDARG;
        std::lock_guard lock(mutex_);
        const auto it = entries_.find(Key(guid));
        if (it == entries_.end()) {
            *size = 0;
            return DXGI_ERROR_NOT_FOUND;
        }
        const auto& entry = it->second;
        const UINT needed = entry.object ? static_cast<UINT>(sizeof(IUnknown*)) : static_cast<UINT>(entry.bytes.size());
        if (!data) {
            *size = needed;
            return S_OK;
        }
        if (*size < needed) {
            *size = needed;
            return DXGI_ERROR_MORE_DATA;
        }
        if (entry.object) {
            IUnknown* object = entry.object.Get();
            object->AddRef();
            std::memcpy(data, &object, sizeof(object));
        } else if (needed) {
            std::memcpy(data, entry.bytes.data(), needed);
        }
        *size = needed;
        return S_OK;
    }

    HRESULT Set(REFGUID guid, UINT size, const void* data) {
        std::lock_guard lock(mutex_);
        if (!data) {
            if (size) return E_INVALIDARG;
            entries_.erase(Key(guid));
            return S_OK;
        }
        try {
            Entry entry;
            entry.bytes.assign(static_cast<const std::uint8_t*>(data), static_cast<const std::uint8_t*>(data) + size);
            entries_[Key(guid)] = std::move(entry);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

    HRESULT SetInterface(REFGUID guid, const IUnknown* object) {
        std::lock_guard lock(mutex_);
        if (!object) {
            entries_.erase(Key(guid));
            return S_OK;
        }
        try {
            Entry entry;
            entry.object = const_cast<IUnknown*>(object);
            entries_[Key(guid)] = std::move(entry);
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        return S_OK;
    }

private:
    using GuidKey = std::array<std::uint8_t, sizeof(GUID)>;
    static GuidKey Key(REFGUID guid) noexcept {
        GuidKey key{};
        std::memcpy(key.data(), &guid, sizeof(GUID));
        return key;
    }
    struct Entry {
        std::vector<std::uint8_t> bytes;
        Microsoft::WRL::ComPtr<IUnknown> object;
    };
    mutable std::mutex mutex_;
    std::map<GuidKey, Entry> entries_;
};

} // namespace xsx::d3d
