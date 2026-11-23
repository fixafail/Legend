#pragma once

#include "shims/xgameruntime/xgr_types.h"

#include <cstdint>
#include <filesystem>

namespace xsx::xgr {

// Erstellt die Vtable für XGameSave (704C3F58-E629-4CC2-B197-30511B996FE2)
void* CreateGameSaveProviderVtableObject(const void* const* fallback_base_vtable);
void ShutdownGameSaveProvider();

// Prüft sichere Container-/Blob-Namen ohne Path Traversal
bool IsSafeSaveComponentName(const char* name);

// Ermittelt das lokale Save-Wurzelverzeichnis (XSX_SAVE_ROOT oder <bin>/../../saves/7952987A)
std::filesystem::path GetSaveRootDirectory();

} // namespace xsx::xgr
