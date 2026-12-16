#pragma once

#include "TKOMCore.h"
#include <cstdint>

namespace tkom::bullet {

// Retired checksum diagnostic. Only the ABI remains.
TKOM_Result SetSolverBoundary(bool enabled);
TKOM_Result ReadSolverBoundary(uint32_t& enabled, uint32_t& advance_calls,
    uint32_t& snapshots, uint32_t& constraints, uint32_t& islands,
    uint32_t& rejected) noexcept;

} // namespace tkom::bullet
