#define TKOMCORE_BUILD
#include "BulletNativeBoundary.h"

namespace tkom::bullet {

// Preserve remote control compatibility without installing the former
// Advance detour. Its assumed count slot (+0x68) is an indexed accessor
// on retail, and the checksum never contributed to the simulation.
// The actual callback replacement lives in BulletMaintenance.cpp.
TKOM_Result SetSolverBoundary(bool enabled) {
    return enabled ? TKOM_ERROR_NOT_SUPPORTED : TKOM_OK;
}

TKOM_Result ReadSolverBoundary(uint32_t& enabled, uint32_t& advance_calls,
    uint32_t& snapshots, uint32_t& constraints, uint32_t& islands,
    uint32_t& rejected) noexcept {
    enabled = advance_calls = snapshots = constraints = islands = rejected = 0;
    return TKOM_OK;
}

} // namespace tkom::bullet
