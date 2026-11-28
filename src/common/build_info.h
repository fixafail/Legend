#pragma once

#include "common/logger.h"

namespace xsx {

// The commit xsx_core.dll was built from, with "-dirty" when tracked files differed from it.
XSX_CORE_API const char* BuildIdentity() noexcept;

} // namespace xsx
