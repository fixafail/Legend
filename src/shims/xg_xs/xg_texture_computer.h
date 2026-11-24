#pragma once

#include "shims/xg_xs/xg_types.h"

#include <windows.h>

namespace xsx::xg {

HRESULT CreateTextureComputerObject(const XG_RESOURCE_DESC* desc, void** computer_out) noexcept;

} // namespace xsx::xg
