#include "EnforceVmFrames.h"
#include <cstring>

namespace tkom::vm {
NativeFrame* PushFrame(NativeThread& thread, uint32_t function, uint32_t entry, uint32_t instance) {
    if (thread.stack_depth >= thread.frames.size() - 1)
        return nullptr;
    auto& frame = thread.frames[++thread.stack_depth];
    frame.instruction_or_code_word = entry;
    frame.function = function;
    frame.instance = instance;
    frame.zeroed_on_push = 0;
    frame.copied_from_thread_0x2C = thread.opaque_2C;
    return &frame;
}

bool PopPlainFrame(NativeThread& thread, uint32_t& current_instance, NativeFrame*& restored) {
    restored = nullptr;
    if (thread.stack_depth == 0 || thread.stack_depth >= thread.frames.size())
        return false;
    const auto& frame = thread.frames[thread.stack_depth];
    if (frame.zeroed_on_push != 0)
        return false;
    thread.opaque_2C = frame.copied_from_thread_0x2C;
    --thread.stack_depth;
    if (thread.stack_depth)
        current_instance = thread.frames[thread.stack_depth].instance;
    restored = &thread.frames[thread.stack_depth];
    return true;
}

bool CanPopValueFrame(const NativeThread& thread, const ValueRestoreTables& tables) {
    if (thread.stack_depth == 0 || thread.stack_depth >= thread.frames.size())
        return false;
    const auto& frame = thread.frames[thread.stack_depth];
    const uint32_t cleanup = frame.zeroed_on_push;
    // Strings at bits 12-15 need engine allocation and ownership callbacks.
    if (cleanup & 0xFFF0F000u)
        return false;
    uint32_t words = 0;
    for (unsigned group = 0; group < 3; ++group) {
        const uint32_t count = (cleanup >> (group * 4)) & 15u;
        const auto& table = tables.groups[group];
        if (count && (!table.descriptors || table.descriptor_count < count))
            return false;
        words += count * 2;
    }
    const uint32_t vector_count = (cleanup >> 16) & 15u;
    if (vector_count && (!tables.vectors || tables.vector_count < vector_count))
        return false;
    for (uint32_t index = 0; index < vector_count; ++index)
        if (!tables.vectors[index])
            return false;
    words += vector_count * 4;
    constexpr uint32_t stack_words = (0x1030 - 0x30) / 4;
    return frame.copied_from_thread_0x2C <= stack_words &&
        words <= stack_words - frame.copied_from_thread_0x2C;
}

bool PopValueFrame(NativeThread& thread, const ValueRestoreTables& tables,
    uint32_t& current_instance, NativeFrame*& restored) {
    restored = nullptr;
    if (!CanPopValueFrame(thread, tables))
        return false;
    auto& frame = thread.frames[thread.stack_depth];
    const uint32_t cleanup = frame.zeroed_on_push;
    uint32_t cursor = frame.copied_from_thread_0x2C;
    const auto* raw_thread = reinterpret_cast<const uint8_t*>(&thread);
    for (unsigned group = 0; group < 3; ++group) {
        const uint32_t count = (cleanup >> (group * 4)) & 15u;
        for (uint32_t index = 0; index < count; ++index) {
            uint32_t value;
            std::memcpy(&value, raw_thread + 0x30 + (cursor + 1) * 4, sizeof(value));
            std::memcpy(tables.groups[group].descriptors + index * 24, &value, sizeof(value));
            cursor += 2;
        }
    }
    const uint32_t vector_count = (cleanup >> 16) & 15u;
    for (uint32_t index = 0; index < vector_count; ++index) {
        for (unsigned component = 0; component < 3; ++component) {
            uint32_t value;
            std::memcpy(&value, raw_thread + 0x30 + (cursor + component + 1) * 4, sizeof(value));
            tables.vectors[index][component] = value;
        }
        cursor += 4;
    }
    frame.zeroed_on_push = 0;
    const bool popped = PopPlainFrame(thread, current_instance, restored);
    frame.zeroed_on_push = cleanup;
    return popped;
}
}
