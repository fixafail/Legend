#include "common/build_info.h"

#include "xsx_build_info.h"

namespace xsx {

XSX_CORE_API const char* BuildIdentity() noexcept {
    return XSX_BUILD_DIRTY ? XSX_BUILD_COMMIT "-dirty" : XSX_BUILD_COMMIT;
}

} // namespace xsx
