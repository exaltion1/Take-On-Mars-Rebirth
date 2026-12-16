#pragma once
#include <cstdint>

namespace tkom::vm {
// Retail integer, scalar SSE and copy dispatch entries, after binary validation.
// The trampoline remains resident until all VM execution has ceased.
bool SetAddBatch(void* module, bool enabled, bool includeComparison = true);
bool GetAddBatchState(void* module, uint32_t& enabled);
uint32_t AddBatchExtraInstructions();
}
