#pragma once

#include "TKOMCore.h"
#include <cstddef>
#include <cstdint>

namespace tkom {

inline bool ValidBatchSpan(const void* pointer, uint32_t count, size_t width) {
    if (!count) return true;
    return pointer && count <= SIZE_MAX / width &&
        static_cast<size_t>(count) * width <= UINTPTR_MAX - reinterpret_cast<uintptr_t>(pointer);
}

inline bool BatchSpansOverlap(const void* a, size_t a_bytes, const void* b, size_t b_bytes) {
    if (!a_bytes || !b_bytes) return false;
    const auto first = reinterpret_cast<uintptr_t>(a);
    const auto second = reinterpret_cast<uintptr_t>(b);
    return first < second + b_bytes && second < first + a_bytes;
}

using BatchRangeFunction = void(*)(void*, uint32_t begin, uint32_t end) noexcept;
TKOM_Result RunEngineBatch(TKOM_Scheduler* scheduler, uint32_t count, uint32_t minimum_grain,
    BatchRangeFunction function, void* context);

enum class NativePoolResult { unavailable, busy, eligible, declined };
using NativePoolTask = bool(*)(TKOM_Scheduler*, void*);
NativePoolResult RunWithIdleSortPool(NativePoolTask task, void* context);

} // namespace tkom
