#pragma once

#include <windows.h>
#include <unknwn.h>

#include <cstddef>
#include <cstdint>

namespace xsx::ds {

// Empirisch aus game_scarlett_master.exe (.rdata) verifizierte DirectStorage-X-IIDs
inline constexpr GUID kIidIDStorageFactoryX1 = {
    0x62959D11, 0xD45F, 0x4884, {0xA0, 0xA3, 0xF7, 0x86, 0x2E, 0xA2, 0x43, 0xAE}};
inline constexpr GUID kIidIDStorageStatusArrayX = {
    0xCD66D752, 0x2786, 0x44F7, {0x90, 0x70, 0xE2, 0xA6, 0xFD, 0xAD, 0x3F, 0x1B}};
inline constexpr GUID kIidIDStorageQueueX1 = {
    0x3C02CB0C, 0xC050, 0x4195, {0x99, 0xA1, 0xA1, 0xCE, 0x94, 0xBA, 0x33, 0xC5}};
inline constexpr GUID kIidIDStorageFileX = {
    0x43704F9F, 0x27C6, 0x4A9F, {0x88, 0x15, 0xD1, 0x65, 0x27, 0x89, 0x4D, 0xF4}};

// Options-Bitmaske in DSTORAGE_REQUEST_X (+0x00)
inline constexpr std::uint64_t kOptionZlibBit               = 0x00000001ULL;
inline constexpr std::uint64_t kOptionCompressionMask       = 0x000000FFULL;
inline constexpr std::uint64_t kOptionDestIsPhysicalPages   = 0x00200000ULL; // Bit 21
inline constexpr std::uint64_t kOptionSourceIsMemory        = 0x00400000ULL; // Bit 22

enum class DStorageRequestSourceType : std::uint64_t {
    File   = 0,
    Memory = 1,
};

struct DSTORAGE_QUEUE_DESC1_X {
    std::uint64_t source_type;
    std::uint16_t capacity;
    std::uint8_t priority;
    std::uint8_t reserved[5];
    const char* name;
    std::uint64_t device_or_flags;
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
    DSTORAGE_QUEUE_DESC1_X desc;
    std::uint16_t empty_slot_count;
    std::uint16_t request_count_until_auto_submit;
    std::uint32_t reserved;
};

struct DSTORAGE_ERROR_FIRST_FAILURE_X {
    HRESULT hresult;
    std::uint32_t command_type;
    DSTORAGE_REQUEST_X request;
};

struct DSTORAGE_ERROR_RECORD_X {
    std::uint32_t failure_count;
    std::uint32_t reserved;
    DSTORAGE_ERROR_FIRST_FAILURE_X first_failure;
};

} // namespace xsx::ds
