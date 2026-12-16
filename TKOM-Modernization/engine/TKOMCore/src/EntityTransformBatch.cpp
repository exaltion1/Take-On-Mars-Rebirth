#define TKOMCORE_BUILD
#include "TKOMCore.h"
#include "EngineBatch.h"

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace {

constexpr uint32_t kMatrixWidth = 12;
constexpr uint32_t kMinimumParallelEntities = 96;

inline void CopyMatrix(const float* source, float* destination) noexcept {
    std::memcpy(destination, source, sizeof(float) * kMatrixWidth);
}

/* The public snapshot ABI is row-major 3x4. Enforce stores four rows
   of three floats, so native object memory cannot be passed directly.
   Keep the add order explicit: this is both the
   reference implementation and the worker implementation, so serial and
   parallel capture/compute/commit runs are bit-identical. */
inline void MultiplyMatrix43(const float* parent, const float* local,
    float* destination) noexcept {
    const float p00 = parent[0], p01 = parent[1], p02 = parent[2], p03 = parent[3];
    const float p10 = parent[4], p11 = parent[5], p12 = parent[6], p13 = parent[7];
    const float p20 = parent[8], p21 = parent[9], p22 = parent[10], p23 = parent[11];

    destination[0] = p00 * local[0] + p01 * local[4] + p02 * local[8];
    destination[1] = p00 * local[1] + p01 * local[5] + p02 * local[9];
    destination[2] = p00 * local[2] + p01 * local[6] + p02 * local[10];
    destination[3] = p00 * local[3] + p01 * local[7] + p02 * local[11] + p03;

    destination[4] = p10 * local[0] + p11 * local[4] + p12 * local[8];
    destination[5] = p10 * local[1] + p11 * local[5] + p12 * local[9];
    destination[6] = p10 * local[2] + p11 * local[6] + p12 * local[10];
    destination[7] = p10 * local[3] + p11 * local[7] + p12 * local[11] + p13;

    destination[8] = p20 * local[0] + p21 * local[4] + p22 * local[8];
    destination[9] = p20 * local[1] + p21 * local[5] + p22 * local[9];
    destination[10] = p20 * local[2] + p21 * local[6] + p22 * local[10];
    destination[11] = p20 * local[3] + p21 * local[7] + p22 * local[11] + p23;
}

struct TransformBatch {
    const float* local = nullptr;
    const float* parent = nullptr;
    float* world = nullptr;
    const uint32_t* input_generations = nullptr;
    uint32_t* committed_generations = nullptr;
};

void UpdateRange(void* raw, uint32_t begin, uint32_t end) noexcept {
    auto& batch = *static_cast<TransformBatch*>(raw);
    for (uint32_t index = begin; index < end; ++index) {
        if (batch.input_generations && batch.committed_generations &&
            batch.input_generations[index] == batch.committed_generations[index]) {
            continue;
        }

        const float* local = batch.local + static_cast<size_t>(index) * kMatrixWidth;
        float* world = batch.world + static_cast<size_t>(index) * kMatrixWidth;
        if (!batch.parent) {
            CopyMatrix(local, world);
        } else {
            const float* parent = batch.parent + static_cast<size_t>(index) * kMatrixWidth;
            MultiplyMatrix43(parent, local, world);
        }
        if (batch.input_generations && batch.committed_generations)
            batch.committed_generations[index] = batch.input_generations[index];
    }
}

} // namespace

extern "C" TKOM_Result __cdecl TKOM_UpdateEntityTransformsBatch(
    TKOM_Scheduler* scheduler, const float* local_matrices43,
    const float* parent_matrices43, uint32_t count, float* world_matrices43,
    const uint32_t* input_generations, uint32_t* committed_generations) {
    if (!count) return TKOM_OK;
    if (!local_matrices43 || !world_matrices43) return TKOM_ERROR_INVALID_ARGUMENT;
    if (input_generations == nullptr && committed_generations != nullptr)
        return TKOM_ERROR_INVALID_ARGUMENT;
    if (input_generations != nullptr && committed_generations == nullptr)
        return TKOM_ERROR_INVALID_ARGUMENT;

    constexpr size_t kMatrixBytesPerEntity = sizeof(float) * kMatrixWidth;
    if (count > SIZE_MAX / kMatrixBytesPerEntity) return TKOM_ERROR_INVALID_ARGUMENT;
    const size_t matrix_bytes = static_cast<size_t>(count) * kMatrixBytesPerEntity;
    if (
        !tkom::ValidBatchSpan(local_matrices43, count, sizeof(float) * kMatrixWidth) ||
        (parent_matrices43 && !tkom::ValidBatchSpan(parent_matrices43, count,
            sizeof(float) * kMatrixWidth)) ||
        !tkom::ValidBatchSpan(world_matrices43, count, sizeof(float) * kMatrixWidth) ||
        (input_generations && !tkom::ValidBatchSpan(input_generations, count, sizeof(uint32_t))) ||
        (committed_generations && !tkom::ValidBatchSpan(committed_generations, count,
            sizeof(uint32_t))) ||
        tkom::BatchSpansOverlap(local_matrices43, matrix_bytes, world_matrices43, matrix_bytes) ||
        (parent_matrices43 && tkom::BatchSpansOverlap(parent_matrices43, matrix_bytes,
            world_matrices43, matrix_bytes))) {
        return TKOM_ERROR_INVALID_ARGUMENT;
    }

    if (input_generations) {
        const auto bytes = static_cast<size_t>(count) * sizeof(uint32_t);
        if (tkom::BatchSpansOverlap(committed_generations, bytes, input_generations, bytes) ||
            tkom::BatchSpansOverlap(committed_generations, bytes, local_matrices43, matrix_bytes) ||
            (parent_matrices43 && tkom::BatchSpansOverlap(committed_generations, bytes,
                parent_matrices43, matrix_bytes)) ||
            tkom::BatchSpansOverlap(committed_generations, bytes, world_matrices43, matrix_bytes) ||
            tkom::BatchSpansOverlap(input_generations, bytes, world_matrices43, matrix_bytes))
            return TKOM_ERROR_INVALID_ARGUMENT;
        // Trim unchanged runs before sizing the batch. One moved object in a
        // large static scene must not wake a pool to scan thousands of stamps.
        uint32_t first = 0;
        while (first < count && input_generations[first] == committed_generations[first]) ++first;
        if (first == count) return TKOM_OK;
        while (count > first + 1 && input_generations[count-1] == committed_generations[count-1]) --count;
        count -= first;
        input_generations += first;
        committed_generations += first;
        local_matrices43 += first * kMatrixWidth;
        if (parent_matrices43) parent_matrices43 += first * kMatrixWidth;
        world_matrices43 += first * kMatrixWidth;
    }

    TransformBatch batch{local_matrices43, parent_matrices43, world_matrices43,
        input_generations, committed_generations};
    /* UpdateEntities is owner-thread code.  Only the captured matrix spans are
       submitted here; all object callbacks and the commit remain on Enforce's
       thread.  Small lists stay serial to avoid graph allocation overhead. */
    const uint32_t grain = count < 1024 ? 32u : 64u;
    if (!scheduler || count < kMinimumParallelEntities || TKOM_GetWorkerCount(scheduler) < 2)
        UpdateRange(&batch, 0, count);
    else {
        const TKOM_Result result = tkom::RunEngineBatch(scheduler, count, grain,
            UpdateRange, &batch);
        if (result != TKOM_OK) return result;
    }
    return TKOM_OK;
}
