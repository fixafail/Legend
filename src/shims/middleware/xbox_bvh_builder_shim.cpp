#include "common/logger.h"

#include <windows.h>

#include <cstdint>

extern "C" {

void* XboxBvhBuilder_Ctor(void* self, void* device11, bool use_async) {
    (void)device11; (void)use_async;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::XboxBvhBuilder");
    return self;
}

void XboxBvhBuilder_Dtor(void* self) {
    (void)self;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::~XboxBvhBuilder");
}

void XboxBvhBuilder_Build(void* self, void* cmd_list, const void* desc, unsigned int num_postbuild, const void* postbuild_descs) {
    (void)self; (void)cmd_list; (void)desc; (void)num_postbuild; (void)postbuild_descs;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::BuildRaytracingAccelerationStructure");
}

void XboxBvhBuilder_BuildBatched2X(void* self, void* cmd_list, unsigned int count, const void* descs) {
    (void)self; (void)cmd_list; (void)count; (void)descs;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::BuildRaytracingAccelerationStructureBatched2X");
}

void XboxBvhBuilder_Copy(void* self, void* cmd_list, std::uint64_t dst, std::uint64_t src, int mode) {
    (void)self; (void)cmd_list; (void)dst; (void)src; (void)mode;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::CopyRaytracingAccelerationStructure");
}

void XboxBvhBuilder_CpuValidateX(void* self, void* cmd_list, const void* desc) {
    (void)self; (void)cmd_list; (void)desc;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::CpuValidateResultX");
}

void XboxBvhBuilder_GetPrebuildInfo(void* self, const void* inputs, const void* stream_desc, void* out_info) {
    (void)self; (void)inputs; (void)stream_desc; (void)out_info;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::GetRaytracingAccelerationStructurePrebuildInfo");
}

HRESULT XboxBvhBuilder_RehydrateBatched2X(void* self, void* cmd_list, unsigned int count, const void* descs, const std::uint64_t* sizes) {
    (void)self; (void)cmd_list; (void)count; (void)descs; (void)sizes;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::RehydrateRaytracingAccelerationStructureBatched2X");
    return E_NOTIMPL;
}

HRESULT XboxBvhBuilder_RehydrateBatchedX(void* self, void* cmd_list, unsigned int count, const void* descs) {
    (void)self; (void)cmd_list; (void)count; (void)descs;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::RehydrateRaytracingAccelerationStructureBatchedX");
    return E_NOTIMPL;
}

HRESULT XboxBvhBuilder_RehydrateX(void* self, void* device11, const void* desc) {
    (void)self; (void)device11; (void)desc;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::RehydrateRaytracingAccelerationStructureX");
    return E_NOTIMPL;
}

void XboxBvhBuilder_Set64BitMortonCodes(void* self, bool enable) {
    (void)self; (void)enable;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::Set64BitMortonCodes");
}

HRESULT XboxBvhBuilder_ValidateRehydrate(void* self, const void* desc) {
    (void)self; (void)desc;
    XSX_LOG_STUB("XboxBvhBuilder.dll", "XboxBvhBuilder::ValidateRehydrateAccelerationStructureBuildDesc");
    return E_NOTIMPL;
}

} // extern "C"
