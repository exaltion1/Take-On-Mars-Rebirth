#define TKOMCORE_BUILD
#include "TKOMCore.h"
#include "EngineBatch.h"

#include <algorithm>
#include <cstdint>

namespace {

bool BranchTaken(uint8_t opcode, uint8_t flags) {
    switch (opcode) {
    case 2: return true;
    case 9: return (flags & 0x01u) == 0;
    case 10: return flags == 0;
    case 11: return (flags & 0x41u) != 0;
    case 12: return flags == 0x01u;
    case 13: return flags == 0x40u;
    case 14: return (flags & 0x40u) == 0;
    default: return false;
    }
}

bool IsControlOpcode(uint8_t opcode) {
    return opcode == 2 || (opcode >= 9 && opcode <= 14);
}

}

extern "C" TKOM_Result __cdecl TKOM_EnforceRunControlFlow(
    const uint8_t* bytecode, uint32_t bytecode_size, uint32_t instruction_offset,
    uint8_t comparison_flags, uint32_t instruction_budget, TKOM_EnforceControlResult* result) {
    if (!bytecode || !result || instruction_offset >= bytecode_size)
        return TKOM_ERROR_INVALID_ARGUMENT;

    result->instruction_offset = instruction_offset;
    result->instructions_executed = 0;
    result->stopped_on_unsupported_opcode = 0;

    while (result->instructions_executed < instruction_budget) {
        const uint32_t current = result->instruction_offset;
        if (bytecode_size - current < 4)
            return TKOM_ERROR_INVALID_ARGUMENT;

        const uint8_t opcode = bytecode[current];
        if (!IsControlOpcode(opcode)) {
            result->stopped_on_unsupported_opcode = 1;
            return TKOM_OK;
        }

        const uint8_t encoded_length = bytecode[current + 1];
        if (encoded_length < 4)
            return TKOM_ERROR_INVALID_ARGUMENT;

        const int16_t displacement = static_cast<int16_t>(
            static_cast<uint16_t>(bytecode[current + 2]) |
            (static_cast<uint16_t>(bytecode[current + 3]) << 8));
        const bool taken = BranchTaken(opcode, comparison_flags);
        int64_t next = static_cast<int64_t>(current) + encoded_length;
        if (taken)
            next = static_cast<int64_t>(current) + static_cast<int64_t>(displacement) * 4;
        if (next < 0 || next >= bytecode_size)
            return TKOM_ERROR_INVALID_ARGUMENT;

        result->instruction_offset = static_cast<uint32_t>(next);
        ++result->instructions_executed;
    }
    return TKOM_OK;
}

extern "C" TKOM_Result __cdecl TKOM_EnforceRunControlFlowBatch(TKOM_Scheduler* scheduler,
    const TKOM_EnforceControlRequest* requests, TKOM_EnforceControlBatchResult* results, uint32_t count) {
    if (!count) return TKOM_OK;
    if (!tkom::ValidBatchSpan(requests, count, sizeof(*requests)) ||
        !tkom::ValidBatchSpan(results, count, sizeof(*results)))
        return TKOM_ERROR_INVALID_ARGUMENT;
    const size_t result_bytes = count * sizeof(*results);
    if (tkom::BatchSpansOverlap(requests, count * sizeof(*requests), results, result_bytes))
        return TKOM_ERROR_INVALID_ARGUMENT;

    uint64_t estimated_steps = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const auto& request = requests[i];
        if (request.bytecode && (!tkom::ValidBatchSpan(request.bytecode, request.bytecode_size, 1) ||
            tkom::BatchSpansOverlap(request.bytecode, request.bytecode_size, results, result_bytes)))
            return TKOM_ERROR_INVALID_ARGUMENT;
        estimated_steps += std::min(request.instruction_budget, 4096u);
    }

    struct Context {
        const TKOM_EnforceControlRequest* requests;
        TKOM_EnforceControlBatchResult* results;
    } context{requests, results};
    const auto average = static_cast<uint32_t>(estimated_steps / count);
    const auto grain = std::max(8u, 32768u / std::max(1u, average));
    return tkom::RunEngineBatch(scheduler, count, grain, [](void* raw, uint32_t begin, uint32_t end) noexcept {
        const auto& job = *static_cast<const Context*>(raw);
        for (uint32_t i = begin; i < end; ++i) {
            const auto& input = job.requests[i];
            auto& output = job.results[i];
            output = {};
            output.status = TKOM_EnforceRunControlFlow(input.bytecode, input.bytecode_size,
                input.instruction_offset, input.comparison_flags, input.instruction_budget, &output.control);
        }
    }, &context);
}
