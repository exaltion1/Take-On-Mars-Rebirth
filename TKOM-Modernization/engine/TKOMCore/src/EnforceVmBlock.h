#pragma once
#include "TKOMCore.h"
#include <cstdint>
#include "EnforceVmFrames.h"

namespace tkom::vm {
// Captured x86 address window. IDs below 0x4000 require object resolution.
struct MemoryWindow {
    uint32_t base;
    uint8_t* bytes;
    uint32_t size;
    // Virtual address of the module reference-pair table captured from +0x78.
    uint32_t reference_table = 0;
};

struct State {
    uint32_t instruction_offset = 0;
    uint32_t instructions_executed = 0;
    uint8_t comparison_flags = 0;
    // Caller-owned stack storage, disjoint from bytecode and captured memory.
    uint32_t* stack = nullptr;
    uint32_t stack_capacity = 0;
    uint32_t stack_depth = 0;
    NativeThread* thread = nullptr;
    uint32_t bytecode_address = 0;
    uint32_t return_depth = 0;
    uint32_t current_instance = 0;
    bool returned = false;
    ValueRestoreTables restore_tables{};
    uint32_t calls_executed = 0;
    uint32_t parameter_address = 0;
};

// Executes supported instructions, leaving the IP at the first unsupported
// instruction for owner-thread fallback. Caller owns the captured memory.
TKOM_Result RunCapturedBlock(const uint8_t* code, uint32_t code_size,
    MemoryWindow memory, uint32_t budget, State& state, bool& fallback);
}
