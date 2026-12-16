#pragma once

#include "TKOMCore.h"

namespace tkom::entity {

/* Retail-only, reversible fast path for Entity::ISetMatrix.  The hook does
   not move entity work to a worker: it removes an exact duplicate write when
   the complete 48-byte Matrix43 and the engine's normalized flag state are
   already present.  Disabled mode always enters the original trampoline. */
TKOM_Result SetMatrixPatch(bool enabled);
TKOM_Result ReadMatrixPatch(uint32_t& enabled, uint32_t& calls,
    uint32_t& skipped, uint32_t& forwarded) noexcept;
TKOM_Result ReadTransformChainStats(uint32_t& r_update_calls,
    uint32_t& bbox_calls, uint32_t& bbox_skipped) noexcept;

} // namespace tkom::entity
