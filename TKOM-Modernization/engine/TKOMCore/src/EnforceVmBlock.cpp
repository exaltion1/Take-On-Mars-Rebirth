#define TKOMCORE_BUILD
#include "EnforceVmBlock.h"
#include <cstring>
#include <emmintrin.h>

namespace tkom::vm {
namespace {
uint32_t ReadWord(const uint8_t* bytes) {
    uint32_t value;
    std::memcpy(&value, bytes, sizeof(value));
    return value;
}

uint8_t* ResolveSpan(MemoryWindow memory, uint32_t address, uint32_t size) {
    if (address < 0x4000 || address < memory.base ||
        (size && address > UINT32_MAX - (size - 1)))
        return nullptr;
    const uint32_t offset = address - memory.base;
    if (offset > memory.size || memory.size - offset < size)
        return nullptr;
    return memory.bytes + offset;
}

uint8_t* Resolve(MemoryWindow memory, uint32_t address) {
    return ResolveSpan(memory, address, 4);
}

uint8_t* ResolveOperand(MemoryWindow memory, uint32_t operand) {
    if (operand >= 0x4000)
        return Resolve(memory, operand);
    if (!memory.reference_table || memory.reference_table > UINT32_MAX - operand * 8)
        return nullptr;
    uint8_t* pair = ResolveSpan(memory, memory.reference_table + operand * 8, 8);
    if (!pair)
        return nullptr;
    uint8_t* instance_slot = Resolve(memory, ReadWord(pair));
    uint8_t* descriptor = ResolveSpan(memory, ReadWord(pair + 4), 14);
    if (!instance_slot || !descriptor)
        return nullptr;
    const uint32_t instance_address = ReadWord(instance_slot);
    uint8_t* instance = ResolveSpan(memory, instance_address, 12);
    if (!instance)
        return nullptr;
    const int32_t word_offset = static_cast<int16_t>(static_cast<uint16_t>(descriptor[12]) |
        (static_cast<uint16_t>(descriptor[13]) << 8));
    const uint32_t address = instance_address + ReadWord(instance + 8) +
        static_cast<uint32_t>(word_offset * 4);
    return Resolve(memory, address);
}

bool SupportedValueOpcode(uint8_t opcode) {
    return opcode == 30 || opcode == 31 || opcode == 37 ||
           opcode == 38 || opcode == 41 || opcode == 54 || opcode == 55 ||
           opcode == 58 || opcode == 59 || opcode == 60 || opcode == 61 || opcode == 62 ||
           opcode == 63 || opcode == 64 || opcode == 66 || opcode == 67;
}
}

TKOM_Result RunCapturedBlock(const uint8_t* code, uint32_t code_size,
    MemoryWindow memory, uint32_t budget, State& state, bool& fallback) {
    fallback = false;
    if (!code || !memory.bytes || memory.base < 0x4000 ||
        state.instruction_offset >= code_size)
        return TKOM_ERROR_INVALID_ARGUMENT;
    if (state.stack_depth > state.stack_capacity || (state.stack_capacity && !state.stack))
        return TKOM_ERROR_INVALID_ARGUMENT;
    if (state.bytecode_address > UINT32_MAX - code_size)
        return TKOM_ERROR_INVALID_ARGUMENT;
    state.instructions_executed = 0;
    state.returned = false;
    while (state.instructions_executed < budget) {
        const uint32_t ip = state.instruction_offset;
        if (state.thread && state.thread->stack_depth > 0 &&
            state.thread->stack_depth < state.thread->frames.size())
            state.thread->frames[state.thread->stack_depth].instruction_or_code_word = state.bytecode_address + ip;
        const uint8_t opcode = code[ip];
        if (opcode == 6) {
            if (code_size - ip < 8)
                return TKOM_ERROR_INVALID_ARGUMENT;
            const uint32_t length = code[ip + 1];
            const uint32_t selector = static_cast<uint32_t>(code[ip + 2]) |
                (static_cast<uint32_t>(code[ip + 3]) << 8);
            NativeThread* thread = state.thread;
            if (!thread || thread->stack_depth == 0 || thread->stack_depth >= 127 ||
                (selector & 0xE000u) || length < 8 || length >= code_size - ip ||
                ReadWord(code + ip + 4) != 0) {
                fallback = true;
                return TKOM_OK;
            }
            const auto& caller = thread->frames[thread->stack_depth];
            uint8_t* function = ResolveSpan(memory, caller.function, 0x24);
            uint8_t* module = function ? ResolveSpan(memory, ReadWord(function + 0x20), 0x8C) : nullptr;
            const uint32_t references = module ? ReadWord(module + 0x88) : 0;
            uint8_t* call = references && references <= UINT32_MAX - selector * 12 ?
                ResolveSpan(memory, references + selector * 12, 12) : nullptr;
            const uint32_t index = call ? static_cast<uint32_t>(call[4]) |
                (static_cast<uint32_t>(call[5]) << 8) : 0;
            if (!call || !index) {
                fallback = true;
                return TKOM_OK;
            }
            uint32_t target_instance = 0;
            uint32_t functions = 0;
            const uint32_t instance_slot_address = ReadWord(call + 8);
            if (instance_slot_address) {
                uint8_t* instance_slot = Resolve(memory, instance_slot_address);
                target_instance = instance_slot ? ReadWord(instance_slot) : 0;
                uint8_t* instance = ResolveSpan(memory, target_instance, 8);
                uint8_t* type = instance ? ResolveSpan(memory, ReadWord(instance + 4), 0x6C) : nullptr;
                if (!type || index > ReadWord(type + 0x68)) {
                    fallback = true;
                    return TKOM_OK;
                }
                functions = ReadWord(type + 0x60);
            } else {
                if (ReadWord(call) != ReadWord(function + 0x20)) {
                    fallback = true;
                    return TKOM_OK;
                }
                functions = ReadWord(module + 0x20);
            }
            uint8_t* slot = functions && functions <= UINT32_MAX - (index - 1) * 4 ?
                Resolve(memory, functions + (index - 1) * 4) : nullptr;
            const uint32_t target_function = slot ? ReadWord(slot) : 0;
            uint8_t* callee = slot ? ResolveSpan(memory, target_function, 0x24) : nullptr;
            const uint32_t entry = callee ? ReadWord(callee + 8) : 0;
            if (!callee || ReadWord(callee + 0x20) != ReadWord(function + 0x20) ||
                callee[0x1C] || callee[0x1D] || entry < state.bytecode_address ||
                entry - state.bytecode_address >= code_size) {
                fallback = true;
                return TKOM_OK;
            }
            thread->opaque_2C = state.stack_depth;
            if (!PushFrame(*thread, target_function, entry, target_instance)) {
                fallback = true;
                return TKOM_OK;
            }
            state.parameter_address = state.bytecode_address + ip + 8;
            if (target_instance)
                state.current_instance = target_instance;
            ++state.calls_executed;
            ++state.instructions_executed;
            state.instruction_offset = entry - state.bytecode_address;
            continue;
        }
        if (opcode == 8) {
            NativeThread* thread = state.thread;
            if (!thread || thread->stack_depth == 0 || thread->stack_depth >= thread->frames.size() ||
                thread->stack_depth <= state.return_depth ||
                !CanPopValueFrame(*thread, state.restore_tables) ||
                thread->frames[thread->stack_depth].copied_from_thread_0x2C > state.stack_capacity) {
                fallback = true;
                return TKOM_OK;
            }
            const auto& parent = thread->frames[thread->stack_depth - 1];
            uint32_t resume = 0;
            const bool leaving = thread->stack_depth - 1 == state.return_depth;
            if (!leaving) {
                if (parent.instruction_or_code_word < state.bytecode_address) {
                    fallback = true;
                    return TKOM_OK;
                }
                resume = parent.instruction_or_code_word - state.bytecode_address;
                if (resume >= code_size || code_size - resume < 2 ||
                    code[resume + 1] >= code_size - resume) {
                    fallback = true;
                    return TKOM_OK;
                }
                resume += code[resume + 1];
            }
            NativeFrame* restored = nullptr;
            if (!PopValueFrame(*thread, state.restore_tables, state.current_instance, restored)) {
                fallback = true;
                return TKOM_OK;
            }
            state.stack_depth = thread->opaque_2C;
            ++state.instructions_executed;
            if (leaving) {
                state.returned = true;
                return TKOM_OK;
            }
            restored->instruction_or_code_word = state.bytecode_address + resume;
            state.instruction_offset = resume;
            continue;
        }
        if (opcode == 21 || opcode == 22 || opcode == 25 || opcode == 26) {
            if (code_size - ip < 8)
                return TKOM_ERROR_INVALID_ARGUMENT;
            const uint32_t length = code[ip + 1];
            if (length < 8 || length >= code_size - ip)
                return TKOM_ERROR_INVALID_ARGUMENT;
            const int32_t signed_count = static_cast<int16_t>(
                static_cast<uint16_t>(code[ip + 2]) | (static_cast<uint16_t>(code[ip + 3]) << 8));
            const uint32_t count = signed_count > 0 ? static_cast<uint32_t>(signed_count) : 0;
            const bool push = opcode == 21 || opcode == 22;
            const uint32_t words = count + 1;
            if ((push && words > state.stack_capacity - state.stack_depth) ||
                (!push && words > state.stack_depth))
                return TKOM_ERROR_INVALID_ARGUMENT;
            const uint32_t descriptor_address = ReadWord(code + ip + 4);
            uint8_t* descriptor = ResolveSpan(memory, descriptor_address, 15);
            if (!descriptor) {
                fallback = true;
                return TKOM_OK;
            }
            const uint32_t data_address = (descriptor[14] & 4u) ? ReadWord(descriptor) : descriptor_address;
            uint8_t* data = count ? ResolveSpan(memory, data_address, count * 4) : nullptr;
            if (count && !data) {
                fallback = true;
                return TKOM_OK;
            }
            if (push) {
                const uint32_t type = static_cast<uint32_t>(descriptor[10]) |
                    (static_cast<uint32_t>(descriptor[11]) << 8);
                state.stack[state.stack_depth++] = (type << 16) | static_cast<uint32_t>(signed_count);
                for (uint32_t index = 0; index < count; ++index)
                    state.stack[state.stack_depth++] = ReadWord(data + index * 4);
            } else {
                for (uint32_t index = count; index > 0; --index) {
                    const uint32_t value = state.stack[--state.stack_depth];
                    std::memcpy(data + (index - 1) * 4, &value, sizeof(value));
                }
                --state.stack_depth;
            }
            state.instruction_offset += length;
            ++state.instructions_executed;
            continue;
        }
        if (opcode == 2 || (opcode >= 9 && opcode <= 14)) {
            TKOM_EnforceControlResult control{};
            const auto result = TKOM_EnforceRunControlFlow(code, code_size, ip,
                state.comparison_flags, budget - state.instructions_executed, &control);
            state.instruction_offset = control.instruction_offset;
            state.instructions_executed += control.instructions_executed;
            if (result != TKOM_OK)
                return result;
            if (state.instructions_executed == budget)
                return TKOM_OK;
            continue;
        }
        if (opcode == 19 || opcode == 20) {
            if (code_size - ip < 8)
                return TKOM_ERROR_INVALID_ARGUMENT;
            const uint32_t length = code[ip + 1];
            if (length < 8 || length >= code_size - ip)
                return TKOM_ERROR_INVALID_ARGUMENT;
            uint8_t* variable = ResolveOperand(memory, ReadWord(code + ip + 4));
            if (!variable) {
                fallback = true;
                return TKOM_OK;
            }
            const uint32_t updated = ReadWord(variable) + (opcode == 19 ? 1u : UINT32_MAX);
            std::memcpy(variable, &updated, sizeof(updated));
            state.instruction_offset += length;
            ++state.instructions_executed;
            continue;
        }
        if (!SupportedValueOpcode(opcode)) {
            fallback = true;
            return TKOM_OK;
        }
        const uint32_t instruction_size = opcode >= 54 ? 16u : 12u;
        if (code_size - ip <= instruction_size)
            return TKOM_ERROR_INVALID_ARGUMENT;
        uint8_t* source = ResolveOperand(memory, ReadWord(code + ip + 4));
        uint8_t* destination = ResolveOperand(memory, ReadWord(code + ip + 8));
        if (!source || !destination) {
            fallback = true;
            return TKOM_OK;
        }
        const uint32_t value = ReadWord(source);
        if (instruction_size == 16) {
            uint8_t* output = ResolveOperand(memory, ReadWord(code + ip + 12));
            if (!output) {
                fallback = true;
                return TKOM_OK;
            }
            const uint32_t right = ReadWord(destination);
            uint32_t computed = 0;
            switch (opcode) {
            case 54: computed = right + value; break;
            case 63: computed = value - right; break;
            case 66: computed = right * value; break;
            case 55:
            case 64:
            case 67: {
                const __m128 left_float = _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int32_t>(right)));
                const __m128 right_float = _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int32_t>(value)));
                computed = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(
                    (opcode == 55 ? _mm_add_ss(left_float, right_float) :
                     opcode == 64 ? _mm_sub_ss(right_float, left_float) :
                                    _mm_mul_ss(left_float, right_float)))));
                break;
            }
            case 58: computed = right & value; break;
            case 59: computed = right | value; break;
            case 60: computed = right ^ value; break;
            case 61: computed = value << (right & 31u); break;
            case 62: {
                const unsigned shift = right & 31u;
                computed = value >> shift;
                if (shift && (value & 0x80000000u))
                    computed |= UINT32_MAX << (32u - shift);
                break;
            }
            }
            std::memcpy(output, &computed, sizeof(computed));
            if (opcode == 58 || opcode == 59)
                state.comparison_flags = computed == 0 ? 0x40 : static_cast<uint8_t>(computed >> 31);
            state.instruction_offset += instruction_size;
            ++state.instructions_executed;
            continue;
        }
        switch (opcode) {
        case 30:
            std::memcpy(destination, &value, sizeof(value));
            break;
        case 31:
            if (ReadWord(destination) != value)
                std::memcpy(destination, &value, sizeof(value));
            break;
        case 37: {
            const __m128 converted = _mm_cvtepi32_ps(_mm_cvtsi32_si128(static_cast<int32_t>(value)));
            const uint32_t bits = static_cast<uint32_t>(_mm_cvtsi128_si32(_mm_castps_si128(converted)));
            std::memcpy(destination, &bits, sizeof(bits));
            break;
        }
        case 38: {
            const int32_t converted = _mm_cvttss_si32(_mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int32_t>(value))));
            std::memcpy(destination, &converted, sizeof(converted));
            break;
        }
        case 41: {
            // Retail uses SUB followed by TEST/SETS, including wraparound.
            const uint32_t difference = ReadWord(destination) - value;
            state.comparison_flags = difference == 0 ? 0x40 :
                static_cast<uint8_t>(difference >> 31);
            break;
        }
        }
        state.instruction_offset += 12;
        ++state.instructions_executed;
    }
    return TKOM_OK;
}
}
