#pragma once

#include "TKOMCore.h"

namespace tkom::render {

TKOM_Result SetInstancePacking(void* verified_module, bool enabled);
TKOM_Result ReadInstancePacking(void* verified_module, uint32_t& enabled, uint32_t& executed, uint32_t* merges=nullptr);

} // namespace tkom::render
