#pragma once

#include "TKOMCore.h"

namespace tkom {

// Call after the original Enforce sort returns on a TKOMCore worker.
// Owner-thread and native-queue fallback execution is not attributed here.
void RecordNativePipelineSort() noexcept;

// Requests a pool increase. A worker handles it after publishing its current
// callback's completion, so the submitting thread never creates a thread.
void RequestWorkerGrowth(TKOM_Scheduler* scheduler, uint32_t wanted) noexcept;

} // namespace tkom
