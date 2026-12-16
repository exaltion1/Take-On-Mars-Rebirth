#define TKOMCORE_BUILD
#include "TKOMCore.h"
#include "EngineBatch.h"

#include <emmintrin.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <vector>

namespace {

constexpr float kWorldUnitsPerMeter = 32.0f;
constexpr float kMetersPerWorldUnit = 1.0f / 32.0f;

}

extern "C" TKOM_Result __cdecl TKOM_BulletTransformToMatrix43(
    const float* transform16, float* matrix43_12) {
    if (!transform16 || !matrix43_12) return TKOM_ERROR_INVALID_ARGUMENT;

    // The engine transposes the 3x3 basis into Matrix43's packed 3x3 area,
    // followed by a packed translation vector.
    // Use unaligned loads/stores because neither Enforce nor Bullet promises
    // external buffer alignment at this adapter boundary.
    __m128 origin = _mm_set_ps(0.0f, transform16[14], transform16[13], transform16[12]);
    origin = _mm_mul_ps(origin, _mm_set1_ps(kWorldUnitsPerMeter));

    matrix43_12[0] = transform16[0]; matrix43_12[1] = transform16[4]; matrix43_12[2] = transform16[8];
    matrix43_12[3] = transform16[1]; matrix43_12[4] = transform16[5]; matrix43_12[5] = transform16[9];
    matrix43_12[6] = transform16[2]; matrix43_12[7] = transform16[6]; matrix43_12[8] = transform16[10];
    matrix43_12[9] = _mm_cvtss_f32(origin);
    matrix43_12[10] = _mm_cvtss_f32(_mm_shuffle_ps(origin, origin, _MM_SHUFFLE(1, 1, 1, 1)));
    matrix43_12[11] = _mm_cvtss_f32(_mm_shuffle_ps(origin, origin, _MM_SHUFFLE(2, 2, 2, 2)));
    return TKOM_OK;
}

extern "C" TKOM_Result __cdecl TKOM_BulletTransformOffsetToMatrix43(
    const float* transform16, const float* offset3, float* matrix43_12) {
    if (!transform16 || !offset3 || !matrix43_12) return TKOM_ERROR_INVALID_ARGUMENT;

    const __m128 scale = _mm_set_ss(kWorldUnitsPerMeter);
    __m128 tx = _mm_mul_ss(_mm_load_ss(transform16 + 12), scale);
    __m128 ty = _mm_mul_ss(_mm_load_ss(transform16 + 13), scale);
    __m128 tz = _mm_mul_ss(_mm_load_ss(transform16 + 14), scale);
    const __m128 vx = _mm_load_ss(offset3), vy = _mm_load_ss(offset3 + 1), vz = _mm_load_ss(offset3 + 2);
    auto dot_row = [&](const float* row) {
        __m128 dot = _mm_mul_ss(_mm_load_ss(row), vx);
        dot = _mm_add_ss(dot, _mm_mul_ss(_mm_load_ss(row + 1), vy));
        dot = _mm_add_ss(dot, _mm_mul_ss(_mm_load_ss(row + 2), vz));
        return dot;
    };
    tx = _mm_sub_ss(tx, dot_row(transform16));
    ty = _mm_sub_ss(ty, dot_row(transform16 + 4));
    tz = _mm_sub_ss(tz, dot_row(transform16 + 8));

    matrix43_12[0] = transform16[0]; matrix43_12[1] = transform16[4]; matrix43_12[2] = transform16[8];
    matrix43_12[3] = transform16[1]; matrix43_12[4] = transform16[5]; matrix43_12[5] = transform16[9];
    matrix43_12[6] = transform16[2]; matrix43_12[7] = transform16[6]; matrix43_12[8] = transform16[10];
    matrix43_12[9] = _mm_cvtss_f32(tx); matrix43_12[10] = _mm_cvtss_f32(ty);
    matrix43_12[11] = _mm_cvtss_f32(tz);
    return TKOM_OK;
}

extern "C" TKOM_Result __cdecl TKOM_BulletMatrix43ToTransform(
    const float* matrix43_12, float* transform16) {
    if (!matrix43_12 || !transform16) return TKOM_ERROR_INVALID_ARGUMENT;

    // Bullet stores three padded basis rows followed by a padded origin row.
    // Matrix43 is a packed 3x3 followed by a packed translation. Assemble
    // without reading beyond the 48-byte input and write all 64 output bytes.
    const __m128 row0 = _mm_set_ps(0.0f, matrix43_12[6], matrix43_12[3], matrix43_12[0]);
    const __m128 row1 = _mm_set_ps(0.0f, matrix43_12[7], matrix43_12[4], matrix43_12[1]);
    const __m128 row2 = _mm_set_ps(0.0f, matrix43_12[8], matrix43_12[5], matrix43_12[2]);
    __m128 origin = _mm_set_ps(0.0f, matrix43_12[11], matrix43_12[10], matrix43_12[9]);
    origin = _mm_mul_ps(origin, _mm_set1_ps(kMetersPerWorldUnit));

    _mm_storeu_ps(transform16, row0);
    _mm_storeu_ps(transform16 + 4, row1);
    _mm_storeu_ps(transform16 + 8, row2);
    _mm_storeu_ps(transform16 + 12, origin);
    return TKOM_OK;
}

namespace {

template<unsigned InputStride, unsigned OutputStride, auto Convert>
TKOM_Result ConvertBatch(TKOM_Scheduler* scheduler, const float* input, float* output, uint32_t count) {
    constexpr size_t input_width = InputStride * sizeof(float);
    constexpr size_t output_width = OutputStride * sizeof(float);
    if (!tkom::ValidBatchSpan(input, count, input_width) || !tkom::ValidBatchSpan(output, count, output_width) ||
        tkom::BatchSpansOverlap(input, count * input_width, output, count * output_width))
        return TKOM_ERROR_INVALID_ARGUMENT;

    struct Context { const float* input; float* output; } context{input, output};
    return tkom::RunEngineBatch(scheduler, count, 8192, [](void* raw, uint32_t begin, uint32_t end) noexcept {
        const auto& job = *static_cast<const Context*>(raw);
        for (uint32_t i = begin; i < end; ++i)
            Convert(job.input + size_t(i) * InputStride, job.output + size_t(i) * OutputStride);
    }, &context);
}

struct OverlapContext {
    const TKOM_Aabb* boxes;
    uint32_t box_count;
    const TKOM_Aabb* queries;
    uint32_t* counts;
};

bool Intersects(const TKOM_Aabb& box, const TKOM_Aabb& query) noexcept {
    return box.min[0] <= query.max[0] && query.min[0] <= box.max[0] &&
        box.min[1] <= query.max[1] && query.min[1] <= box.max[1] &&
        box.min[2] <= query.max[2] && query.min[2] <= box.max[2];
}

void CountOverlaps(void* raw, uint32_t begin, uint32_t end) noexcept {
    const auto& job = *static_cast<const OverlapContext*>(raw);
    for (uint32_t i = begin; i < end; ++i) {
        const auto& query = job.queries[i];
        uint32_t count = 0;
        for (uint32_t j = 0; j < job.box_count; ++j) {
            count += Intersects(job.boxes[j], query);
        }
        job.counts[i] = count;
    }
}

} // namespace

struct TKOM_AabbSnapshot {
    struct Node {
        TKOM_Aabb bounds;
        uint32_t escape;
        uint32_t begin;
        uint32_t count;
    };
    std::vector<TKOM_Aabb> boxes;
    std::vector<Node> nodes;
};

namespace {

constexpr uint32_t kBoxesPerLeaf = 8;
constexpr uint32_t kMaximumSnapshotBoxes = 1u << 22;

void BuildSnapshotNode(TKOM_AabbSnapshot& snapshot, uint32_t begin, uint32_t end) {
    TKOM_Aabb bounds = snapshot.boxes[begin];
    for (uint32_t i = begin + 1; i < end; ++i) {
        const auto& box = snapshot.boxes[i];
        for (int axis = 0; axis < 3; ++axis) {
            bounds.min[axis] = std::min(bounds.min[axis], box.min[axis]);
            bounds.max[axis] = std::max(bounds.max[axis], box.max[axis]);
        }
    }

    const auto index = snapshot.nodes.size();
    snapshot.nodes.push_back({bounds, 0, begin, end - begin});
    if (end - begin > kBoxesPerLeaf) {
        int axis = 0;
        for (int alternative = 1; alternative < 3; ++alternative) {
            if (double(bounds.max[alternative]) - bounds.min[alternative] >
                double(bounds.max[axis]) - bounds.min[axis]) axis = alternative;
        }
        const uint32_t middle = begin + (end - begin) / 2;
        auto boxes = snapshot.boxes.begin();
        std::nth_element(boxes + begin, boxes + middle, boxes + end,
            [axis](const TKOM_Aabb& left, const TKOM_Aabb& right) {
                return double(left.min[axis]) + left.max[axis] < double(right.min[axis]) + right.max[axis];
            });
        BuildSnapshotNode(snapshot, begin, middle);
        BuildSnapshotNode(snapshot, middle, end);
    }
    snapshot.nodes[index].escape = static_cast<uint32_t>(snapshot.nodes.size());
}

bool Contains(const TKOM_Aabb& outer, const TKOM_Aabb& inner) noexcept {
    return outer.min[0] <= inner.min[0] && inner.max[0] <= outer.max[0] &&
        outer.min[1] <= inner.min[1] && inner.max[1] <= outer.max[1] &&
        outer.min[2] <= inner.min[2] && inner.max[2] <= outer.max[2];
}

struct SnapshotQueryContext {
    const TKOM_AabbSnapshot& snapshot;
    const TKOM_Aabb* queries;
    uint32_t* counts;
};

bool ValidSnapshotQuery(const TKOM_AabbSnapshot* snapshot, const TKOM_Aabb* queries,
    uint32_t query_count, const uint32_t* overlap_counts) {
    return snapshot && tkom::ValidBatchSpan(queries, query_count, sizeof(*queries)) &&
        tkom::ValidBatchSpan(overlap_counts, query_count, sizeof(*overlap_counts)) &&
        !tkom::BatchSpansOverlap(queries, query_count * sizeof(*queries), overlap_counts,
            query_count * sizeof(*overlap_counts));
}

void QuerySnapshot(void* raw, uint32_t begin, uint32_t end) noexcept {
    const auto& job = *static_cast<const SnapshotQueryContext*>(raw);
    for (uint32_t i = begin; i < end; ++i) {
        const auto& query = job.queries[i];
        uint32_t count = 0;
        for (uint32_t index = 0; index < job.snapshot.nodes.size();) {
            const auto& node = job.snapshot.nodes[index];
            if (!Intersects(node.bounds, query)) {
                index = node.escape;
            } else if (Contains(query, node.bounds)) {
                count += node.count;
                index = node.escape;
            } else if (node.count <= kBoxesPerLeaf) {
                for (uint32_t n = node.begin; n < node.begin + node.count; ++n)
                    count += Intersects(job.snapshot.boxes[n], query);
                ++index;
            } else {
                ++index;
            }
        }
        job.counts[i] = count;
    }
}

} // namespace

extern "C" TKOM_Result __cdecl TKOM_CreateAabbSnapshot(
    const TKOM_Aabb* boxes, uint32_t box_count, TKOM_AabbSnapshot** snapshot) {
    if (!snapshot) return TKOM_ERROR_INVALID_ARGUMENT;
    *snapshot = nullptr;
    if (box_count > kMaximumSnapshotBoxes || !tkom::ValidBatchSpan(boxes, box_count, sizeof(*boxes)))
        return TKOM_ERROR_INVALID_ARGUMENT;

    // Keep subnormal bounds ordered even if the capturing thread uses DAZ.
    struct BuildFpMode {
        uint32_t original = _mm_getcsr();
        BuildFpMode() { _mm_setcsr((original | 0x1F80u) & ~0x8040u); }
        ~BuildFpMode() { _mm_setcsr(original); }
    } mode;
    try {
        auto result = std::make_unique<TKOM_AabbSnapshot>();
        if (box_count) {
            for (uint32_t i = 0; i < box_count; ++i) {
                for (int axis = 0; axis < 3; ++axis) {
                    if (!std::isfinite(boxes[i].min[axis]) || !std::isfinite(boxes[i].max[axis]) ||
                        boxes[i].min[axis] > boxes[i].max[axis])
                        return TKOM_ERROR_INVALID_ARGUMENT;
                }
            }
            result->boxes.assign(boxes, boxes + box_count);
            result->nodes.reserve(2 * ((box_count + 3) / 4));
            BuildSnapshotNode(*result, 0, box_count);
        }
        *snapshot = result.release();
        return TKOM_OK;
    } catch (const std::bad_alloc&) {
        return TKOM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return TKOM_ERROR_INTERNAL;
    }
}

extern "C" TKOM_Result __cdecl TKOM_QueryAabbSnapshot(TKOM_Scheduler* scheduler,
    const TKOM_AabbSnapshot* snapshot, const TKOM_Aabb* queries, uint32_t query_count,
    uint32_t* overlap_counts) {
    if (!ValidSnapshotQuery(snapshot, queries, query_count, overlap_counts))
        return TKOM_ERROR_INVALID_ARGUMENT;
    if (!query_count) return TKOM_OK;
    SnapshotQueryContext job{*snapshot, queries, overlap_counts};
    const uint32_t grain = snapshot->nodes.size() <= 1 ? 4096 : 256;
    return tkom::RunEngineBatch(scheduler, query_count, grain, QuerySnapshot, &job);
}

extern "C" void __cdecl TKOM_DestroyAabbSnapshot(TKOM_AabbSnapshot* snapshot) {
    delete snapshot;
}

struct TKOM_AabbQueryBatch {
    struct Range {
        SnapshotQueryContext* context;
        uint32_t begin;
        uint32_t end;
        uint32_t fp_control;
    };
    SnapshotQueryContext context;
    std::array<Range, 32> ranges{};
    TKOM_TaskGraph* graph = nullptr;
};

extern "C" TKOM_Result __cdecl TKOM_SubmitAabbSnapshotQueries(TKOM_Scheduler* scheduler,
    const TKOM_AabbSnapshot* snapshot, const TKOM_Aabb* queries, uint32_t query_count,
    uint32_t* overlap_counts, TKOM_AabbQueryBatch** batch) {
    if (!batch) return TKOM_ERROR_INVALID_ARGUMENT;
    *batch = nullptr;
    if (!ValidSnapshotQuery(snapshot, queries, query_count, overlap_counts))
        return TKOM_ERROR_INVALID_ARGUMENT;
    const uint32_t workers = TKOM_GetWorkerCount(scheduler);
    const uint32_t fp_control = _mm_getcsr();
    // Unmasked FP traps cannot safely be moved to another thread.
    if (!workers || (fp_control & 0x1F80u) != 0x1F80u)
        return TKOM_ERROR_NOT_SUPPORTED;

    std::unique_ptr<TKOM_AabbQueryBatch> jobs(new (std::nothrow) TKOM_AabbQueryBatch{{*snapshot, queries, overlap_counts}});
    if (!jobs) return TKOM_ERROR_OUT_OF_MEMORY;
    std::array<TKOM_TaskDesc, 32> tasks{};
    constexpr uint32_t queries_per_chunk = 256;
    const uint32_t demand = query_count / queries_per_chunk + (query_count % queries_per_chunk != 0);
    const uint32_t chunks = std::min(workers, std::min(demand, static_cast<uint32_t>(tasks.size())));
    for (uint32_t i = 0; i < chunks; ++i) {
        jobs->ranges[i] = {&jobs->context,
            static_cast<uint32_t>(uint64_t(query_count) * i / chunks),
            static_cast<uint32_t>(uint64_t(query_count) * (i + 1) / chunks), fp_control};
        tasks[i] = {[](void* raw) {
            const auto& range = *static_cast<const TKOM_AabbQueryBatch::Range*>(raw);
            const uint32_t worker_fp_control = _mm_getcsr();
            _mm_setcsr(range.fp_control);
            QuerySnapshot(range.context, range.begin, range.end);
            _mm_setcsr(worker_fp_control);
        }, &jobs->ranges[i], TKOM_PRIORITY_NORMAL, 0};
    }

    const auto submitted = TKOM_SubmitGraph(scheduler, tasks.data(), chunks, nullptr, 0, &jobs->graph);
    if (submitted != TKOM_OK) return submitted;
    *batch = jobs.release();
    return TKOM_OK;
}

extern "C" TKOM_Result __cdecl TKOM_WaitAabbQueryBatch(TKOM_AabbQueryBatch* batch, uint32_t timeout_ms) {
    return batch ? TKOM_WaitGraph(batch->graph, timeout_ms) : TKOM_ERROR_INVALID_ARGUMENT;
}

extern "C" TKOM_Result __cdecl TKOM_DestroyAabbQueryBatch(TKOM_AabbQueryBatch* batch) {
    if (!batch) return TKOM_ERROR_INVALID_ARGUMENT;
    const auto result = TKOM_DestroyGraph(batch->graph);
    if (result == TKOM_OK) delete batch;
    return result;
}

extern "C" TKOM_Result __cdecl TKOM_BulletTransformsToMatrix43Batch(
    TKOM_Scheduler* scheduler, const float* transforms16, float* matrices43_12, uint32_t count) {
    return ConvertBatch<16, 12, TKOM_BulletTransformToMatrix43>(scheduler, transforms16, matrices43_12, count);
}

extern "C" TKOM_Result __cdecl TKOM_BulletMatrices43ToTransformsBatch(
    TKOM_Scheduler* scheduler, const float* matrices43_12, float* transforms16, uint32_t count) {
    return ConvertBatch<12, 16, TKOM_BulletMatrix43ToTransform>(scheduler, matrices43_12, transforms16, count);
}

extern "C" TKOM_Result __cdecl TKOM_CountAabbOverlapsBatch(TKOM_Scheduler* scheduler,
    const TKOM_Aabb* boxes, uint32_t box_count, const TKOM_Aabb* queries, uint32_t query_count,
    uint32_t* overlap_counts) {
    if (!tkom::ValidBatchSpan(boxes, box_count, sizeof(*boxes)) ||
        !tkom::ValidBatchSpan(queries, query_count, sizeof(*queries)) ||
        !tkom::ValidBatchSpan(overlap_counts, query_count, sizeof(*overlap_counts)))
        return TKOM_ERROR_INVALID_ARGUMENT;
    const size_t result_bytes = query_count * sizeof(*overlap_counts);
    if (tkom::BatchSpansOverlap(boxes, box_count * sizeof(*boxes), overlap_counts, result_bytes) ||
        tkom::BatchSpansOverlap(queries, query_count * sizeof(*queries), overlap_counts, result_bytes))
        return TKOM_ERROR_INVALID_ARGUMENT;

    OverlapContext context{boxes, box_count, queries, overlap_counts};
    const uint32_t grain = std::max<uint32_t>(16, 65536u / std::max<uint32_t>(box_count, 1));
    return tkom::RunEngineBatch(scheduler, query_count, grain, CountOverlaps, &context);
}
