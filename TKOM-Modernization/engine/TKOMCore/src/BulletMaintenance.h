#pragma once

#include "EngineBatch.h"

namespace tkom::bullet {

using BorrowNativePool = NativePoolResult(*)(NativePoolTask, void*);
TKOM_Result SetBroadphaseMaintenance(void* verified_module, bool enabled, BorrowNativePool borrow = nullptr);
TKOM_Result ReadBroadphaseMaintenance(void* verified_module, uint32_t& enabled,
    uint32_t& calls, uint32_t& delegated);
void ReadBroadphaseReasons(uint32_t group, uint32_t& first, uint32_t& second,
    uint32_t& third) noexcept;

/* Replaces only the verified, side-effect-free btTransform -> Matrix43 helper.
   The original ABI writes the hidden return buffer supplied as the first
   argument and takes the btTransform as the second argument. */
TKOM_Result SetTransformPatch(bool enabled);
TKOM_Result ReadTransformPatch(uint32_t& enabled, uint32_t& executed,
    uint32_t& active) noexcept;

#if defined(_M_IX86)

using OptimizeTree = void (__thiscall*)(void* tree, int32_t passes);

// The caller owns both trees until this returns and must have verified that
// they share no nodes. False means neither tree was modified.
bool TryMaintainTrees(TKOM_Scheduler* scheduler, TKOM_TaskGraph** reusable_task,
    OptimizeTree optimize, void* dynamic_tree, int32_t dynamic_passes,
    void* fixed_tree, int32_t fixed_passes);
#endif

} // namespace tkom::bullet
