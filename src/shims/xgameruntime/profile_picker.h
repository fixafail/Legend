#pragma once

#include <windows.h>
#include <atomic>

namespace xsx::xgr {

HRESULT PickLocalProfile(const std::atomic<bool>& cancelled);

}
