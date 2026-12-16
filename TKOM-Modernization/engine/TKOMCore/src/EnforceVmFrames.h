#pragma once
#include "../../../reverse-engineering/include/EnforceRetailSubsystemLayouts.hpp"

namespace tkom::vm {
using NativeFrame = enforce_retail_x86::ScriptVmFrame;
using NativeThread = enforce_retail_x86::ScriptThread;

// Function address and entry are captured x86 values. Frames retain native
// addresses so their bytes can be compared with the engine's frame array.
NativeFrame* PushFrame(NativeThread& thread, uint32_t function, uint32_t entry, uint32_t instance);
// Returns false before mutation when cleanup needs engine-managed resources.
bool PopPlainFrame(NativeThread& thread, uint32_t& current_instance, NativeFrame*& restored);

struct ScalarRestoreTable {
    uint8_t* descriptors = nullptr;
    uint32_t descriptor_count = 0;
};
// Retail context tables at +0x114, +0x124 and +0x120, respectively.
// Caller-owned targets and descriptor storage must be disjoint from the
// NativeThread and from these lookup arrays, and stay valid through the pop.
struct ValueRestoreTables {
    ScalarRestoreTable groups[3];
    // Resolved component arrays from the descriptor table at context +0x118.
    uint32_t* const* vectors = nullptr;
    uint32_t vector_count = 0;
};
bool CanPopValueFrame(const NativeThread& thread, const ValueRestoreTables& tables);
bool PopValueFrame(NativeThread& thread, const ValueRestoreTables& tables,
    uint32_t& current_instance, NativeFrame*& restored);
}
