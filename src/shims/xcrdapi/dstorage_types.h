#pragma once

#include <windows.h>
#include <unknwn.h>

#include <cstddef>
#include <cstdint>

namespace xsx::ds {

// DirectStorage X interface IIDs (factory X..X2 and queue X..X2 extend each other).
inline constexpr GUID kIidIDStorageFactoryX = {0xFB3B54AC, 0xBF82, 0x463A, {0xB7, 0x77, 0x73, 0x19, 0x58, 0x37, 0x86, 0x4D}};
inline constexpr GUID kIidIDStorageFactoryX1 = {0xC74C2A5B, 0x1E43, 0x46A5, {0xA2, 0x24, 0x91, 0x16, 0x35, 0x8E, 0x11, 0x18}};
inline constexpr GUID kIidIDStorageFactoryX2 = {0x62959D11, 0xD45F, 0x4884, {0xA0, 0xA3, 0xF7, 0x86, 0x2E, 0xA2, 0x43, 0xAE}};
inline constexpr GUID kIidIDStorageStatusArrayX = {0xCD66D752, 0x2786, 0x44F7, {0x90, 0x70, 0xE2, 0xA6, 0xFD, 0xAD, 0x3F, 0x1B}};
inline constexpr GUID kIidIDStorageQueueX = {0xA3F6649A, 0x8C2C, 0x4B3A, {0x8B, 0x6E, 0x10, 0x18, 0x6A, 0x04, 0xB9, 0xBC}};
inline constexpr GUID kIidIDStorageQueueX1 = {0x3C02CB0C, 0xC050, 0x4195, {0x99, 0xA1, 0xA1, 0xCE, 0x94, 0xBA, 0x33, 0xC5}};
inline constexpr GUID kIidIDStorageQueueX2 = {0x3AF5C948, 0x6297, 0x426C, {0xBF, 0xFC, 0x8F, 0x18, 0x95, 0x9F, 0xB8, 0x7B}};
inline constexpr GUID kIidIDStorageFileX = {
    0x43704F9F, 0x27C6, 0x4A9F, {0x88, 0x15, 0xD1, 0x65, 0x27, 0x89, 0x4D, 0xF4}};

// Options-Bitmaske in DSTORAGE_REQUEST_X (+0x00)
inline constexpr std::uint64_t kOptionZlibBit               = 0x00000001ULL;
inline constexpr std::uint64_t kOptionBcpackMask            = 0x0000001EULL;
inline constexpr std::uint64_t kOptionSwizzleMask           = 0x001FFFE0ULL;
inline constexpr std::uint64_t kOptionProcessingMask        = kOptionZlibBit | kOptionBcpackMask | kOptionSwizzleMask;
inline constexpr std::uint64_t kOptionDestIsPhysicalPages   = 0x00200000ULL; // Bit 21
inline constexpr std::uint64_t kOptionSourceIsMemory        = 0x00400000ULL; // Bit 22

enum class DStorageRequestSourceType : std::uint64_t {
    File   = 0,
    Memory = 1,
};

struct DSTORAGE_QUEUE_DESC_X {
    std::uint64_t source_type;
    std::uint16_t capacity;
    std::int8_t priority;
    std::uint8_t reserved[5];
    const char* name;
};
static_assert(sizeof(DSTORAGE_QUEUE_DESC_X) == 24);

struct DSTORAGE_QUEUE_DESC1_X {
    DSTORAGE_QUEUE_DESC_X base;
    std::uint64_t options;
};
static_assert(sizeof(DSTORAGE_QUEUE_DESC1_X) == 32, "DSTORAGE_QUEUE_DESC1_X must match x64 layout");

struct DSTORAGE_REQUEST_X {
    std::uint64_t options;
    void* destination;
    std::uint16_t page_offset;
    std::uint16_t reserved0;
    std::uint32_t reserved1;
    std::uint32_t destination_size;
    std::uint32_t reserved2;
    void* source;
    std::uint64_t file_offset;
    std::uint32_t source_size;
    std::uint32_t intermediate_size;
    std::uint64_t cancellation_tag;
    const char* name;
};
static_assert(sizeof(DSTORAGE_REQUEST_X) == 0x48, "DSTORAGE_REQUEST_X must be 72 bytes");

struct DSTORAGE_QUEUE_INFO_X {
    DSTORAGE_QUEUE_DESC_X desc;
    std::uint16_t empty_slot_count;
    std::uint16_t request_count_until_auto_submit;
    std::uint32_t reserved;
};
static_assert(offsetof(DSTORAGE_QUEUE_INFO_X, empty_slot_count) == 24 && sizeof(DSTORAGE_QUEUE_INFO_X) == 32);

struct DSTORAGE_ERROR_FIRST_FAILURE_X {
    HRESULT hresult;
    std::uint32_t command_type;
    union {
        struct {
            std::uint64_t options;
            void* destination;
            std::uint32_t destination_size;
            wchar_t filename[MAX_PATH];
            std::uint64_t file_offset;
            void* source;
            std::uint32_t source_size;
            std::uint64_t cancellation_tag;
            char name[64];
        } request;
        struct { void* array; UINT index; } status;
        struct { void* fence; std::uint64_t value; } signal;
    };
};

struct DSTORAGE_ERROR_RECORD_X {
    std::uint32_t failure_count;
    std::uint32_t reserved;
    DSTORAGE_ERROR_FIRST_FAILURE_X first_failure;
};
static_assert(offsetof(DSTORAGE_ERROR_FIRST_FAILURE_X, request.file_offset) == 552);
static_assert(sizeof(DSTORAGE_ERROR_RECORD_X) == 656);

} // namespace xsx::ds
