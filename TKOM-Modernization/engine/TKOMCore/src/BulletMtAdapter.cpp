#define TKOMCORE_BUILD
#include "TKOMCore.h"
#include "EngineBatch.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <new>
#include <unordered_map>
#include <vector>

/* This is the narrow compatibility layer corresponding to Bullet's
   btBatchedConstraints/btITaskScheduler boundary. It deliberately contains
   no Enforce object pointers: the caller captures stable body IDs first, and
   the callback owns the compute/commit policy. */
struct TKOM_BulletConstraintBatchPlan {
    std::vector<uint32_t> order;
    std::vector<uint32_t> phase_offsets;
};

struct TKOM_BulletIslandPlan {
    std::vector<uint32_t> order;
    std::vector<uint32_t> island_offsets;
};

namespace {

constexpr uint32_t kMaximumConstraints = 1u << 20;

using BodyPhases = std::unordered_map<uint32_t, std::vector<uint32_t>>;

bool Occupied(const BodyPhases& body_phases, uint32_t body, uint32_t phase) {
    const auto found = body_phases.find(body);
    if (found == body_phases.end()) return false;
    const auto& phases = found->second;
    return std::binary_search(phases.begin(), phases.end(), phase);
}

void Mark(BodyPhases& body_phases, uint32_t body, uint32_t phase) {
    body_phases[body].push_back(phase);
}

struct PhaseContext {
    const TKOM_BulletConstraintBatchPlan* plan;
    TKOM_BulletConstraintBatchFunction function;
    void* user_context;
    uint32_t order_begin;
};

struct ChunkContext {
    const PhaseContext* phase;
    uint32_t begin;
    uint32_t end;
};

void __cdecl RunPhaseChunk(void* raw) {
    const auto& chunk = *static_cast<const ChunkContext*>(raw);
    const auto& phase = *chunk.phase;
    phase.function(phase.user_context,
        phase.plan->order.data() + phase.order_begin + chunk.begin,
        chunk.end - chunk.begin);
}

struct ParallelForContext {
    TKOM_BulletParallelForFunction function;
    void* user_context;
};

struct ParallelForRange {
    const ParallelForContext* parent;
    uint32_t begin;
    uint32_t end;
};

void __cdecl RunParallelForRange(void* raw) {
    const auto& range = *static_cast<const ParallelForRange*>(raw);
    range.parent->function(range.parent->user_context, range.begin, range.end);
}

struct ParallelSumContext {
    TKOM_BulletParallelSumFunction function;
    void* user_context;
    float* partials;
};

struct ParallelSumRange {
    const ParallelSumContext* parent;
    uint32_t slot;
    uint32_t begin;
    uint32_t end;
};

struct IslandTaskContext {
    const TKOM_BulletIslandPlan* plan;
    TKOM_BulletIslandFunction function;
    void* user_context;
    uint32_t island_index;
};

void __cdecl RunIsland(void* raw) {
    const auto& task = *static_cast<const IslandTaskContext*>(raw);
    const uint32_t begin = task.plan->island_offsets[task.island_index];
    const uint32_t end = task.plan->island_offsets[task.island_index + 1u];
    task.function(task.user_context, task.island_index,
        task.plan->order.data() + begin, end - begin);
}

void __cdecl RunParallelSumRange(void* raw) {
    const auto& range = *static_cast<const ParallelSumRange*>(raw);
    range.parent->partials[range.slot] = range.parent->function(
        range.parent->user_context, range.begin, range.end);
}

uint32_t RangeChunkCount(uint32_t count, uint32_t grain_size, uint32_t* width) {
    constexpr uint32_t kMaxGraphTasks = 100000u;
    uint64_t effective_width = grain_size;
    if (count > kMaxGraphTasks) {
        const uint64_t minimum_width =
            (static_cast<uint64_t>(count) + kMaxGraphTasks - 1u) / kMaxGraphTasks;
        if (effective_width < minimum_width) effective_width = minimum_width;
    }
    if (effective_width > UINT32_MAX) effective_width = UINT32_MAX;
    *width = static_cast<uint32_t>(effective_width);
    return static_cast<uint32_t>((static_cast<uint64_t>(count) + effective_width - 1u) /
        effective_width);
}

TKOM_Result RunParallelFor(TKOM_Scheduler* scheduler, uint32_t begin, uint32_t end,
    uint32_t grain_size, TKOM_BulletParallelForFunction function, void* context) {
    if (!function || !grain_size || begin > end) return TKOM_ERROR_INVALID_ARGUMENT;
    if (begin == end) return TKOM_OK;
    const uint32_t count = end - begin;
    if (!scheduler || TKOM_GetWorkerCount(scheduler) < 2u) {
        try {
            function(context, begin, end);
            return TKOM_OK;
        } catch (...) {
            return TKOM_ERROR_INTERNAL;
        }
    }

    uint32_t width = 0;
    const uint32_t chunk_count = RangeChunkCount(count, grain_size, &width);
    if (chunk_count < 2u) {
        try {
            function(context, begin, end);
            return TKOM_OK;
        } catch (...) {
            return TKOM_ERROR_INTERNAL;
        }
    }
    try {
        ParallelForContext parent{function, context};
        std::vector<ParallelForRange> ranges(chunk_count);
        std::vector<TKOM_TaskDesc> tasks(chunk_count);
        for (uint32_t i = 0; i < chunk_count; ++i) {
            const uint64_t chunk_begin = static_cast<uint64_t>(begin) +
                static_cast<uint64_t>(i) * width;
            const uint32_t chunk_end = static_cast<uint32_t>(std::min<uint64_t>(
                static_cast<uint64_t>(end), chunk_begin + width));
            ranges[i] = {&parent, static_cast<uint32_t>(chunk_begin), chunk_end};
            tasks[i] = {RunParallelForRange, &ranges[i], TKOM_PRIORITY_NORMAL, 0};
        }
        TKOM_TaskGraph* graph = nullptr;
        const TKOM_Result submitted = TKOM_SubmitGraph(scheduler, tasks.data(), chunk_count,
            nullptr, 0, &graph);
        if (submitted != TKOM_OK) return submitted;
        const TKOM_Result waited = TKOM_WaitGraph(graph, UINT32_MAX);
        const TKOM_Result destroyed = TKOM_DestroyGraph(graph);
        if (waited != TKOM_OK) return waited;
        return destroyed;
    } catch (const std::bad_alloc&) {
        return TKOM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return TKOM_ERROR_INTERNAL;
    }
}

TKOM_Result RunParallelSum(TKOM_Scheduler* scheduler, uint32_t begin, uint32_t end,
    uint32_t grain_size, TKOM_BulletParallelSumFunction function, void* context,
    float* result) {
    if (!function || !grain_size || begin > end || !result) return TKOM_ERROR_INVALID_ARGUMENT;
    *result = 0.0f;
    if (begin == end) return TKOM_OK;
    const uint32_t count = end - begin;
    uint32_t width = 0;
    const uint32_t chunk_count = RangeChunkCount(count, grain_size, &width);
    try {
        if (!scheduler || TKOM_GetWorkerCount(scheduler) < 2u || chunk_count < 2u) {
            *result = function(context, begin, end);
            return TKOM_OK;
        }
        std::vector<float> partials(chunk_count, 0.0f);
        ParallelSumContext parent{function, context, partials.data()};
        std::vector<ParallelSumRange> ranges(chunk_count);
        std::vector<TKOM_TaskDesc> tasks(chunk_count);
        for (uint32_t i = 0; i < chunk_count; ++i) {
            const uint64_t chunk_begin = static_cast<uint64_t>(begin) +
                static_cast<uint64_t>(i) * width;
            const uint32_t chunk_end = static_cast<uint32_t>(std::min<uint64_t>(
                static_cast<uint64_t>(end), chunk_begin + width));
            ranges[i] = {&parent, i, static_cast<uint32_t>(chunk_begin), chunk_end};
            tasks[i] = {RunParallelSumRange, &ranges[i], TKOM_PRIORITY_NORMAL, 0};
        }
        TKOM_TaskGraph* graph = nullptr;
        const TKOM_Result submitted = TKOM_SubmitGraph(scheduler, tasks.data(), chunk_count,
            nullptr, 0, &graph);
        if (submitted != TKOM_OK) return submitted;
        const TKOM_Result waited = TKOM_WaitGraph(graph, UINT32_MAX);
        const TKOM_Result destroyed = TKOM_DestroyGraph(graph);
        if (waited != TKOM_OK) return waited;
        if (destroyed != TKOM_OK) return destroyed;
        /* Reduction order is chunk order, independent of completion order. This
           keeps the Bullet owner-visible result deterministic across workers. */
        float total = 0.0f;
        for (const float partial : partials) total += partial;
        *result = total;
        return TKOM_OK;
    } catch (const std::bad_alloc&) {
        return TKOM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return TKOM_ERROR_INTERNAL;
    }
}

} // namespace

extern "C" TKOM_Result __cdecl TKOM_BulletBuildConstraintBatches(
    const uint32_t* body_a, const uint32_t* body_b, uint32_t constraint_count,
    TKOM_BulletConstraintBatchPlan** plan) {
    if (!plan || (constraint_count && (!body_a || !body_b)) ||
        constraint_count > kMaximumConstraints) return TKOM_ERROR_INVALID_ARGUMENT;
    *plan = nullptr;
    try {
        auto result = std::make_unique<TKOM_BulletConstraintBatchPlan>();
        result->order.reserve(constraint_count);
        std::vector<uint32_t> phases(constraint_count, 0);
        BodyPhases body_phases;
        body_phases.reserve(static_cast<size_t>(constraint_count) * 2u);
        uint32_t phase_count = 0;
        for (uint32_t i = 0; i < constraint_count; ++i) {
            uint32_t phase = 0;
            while (Occupied(body_phases, body_a[i], phase) ||
                   Occupied(body_phases, body_b[i], phase)) {
                ++phase;
            }
            phases[i] = phase;
            if (phase + 1 > phase_count) phase_count = phase + 1;
            Mark(body_phases, body_a[i], phase);
            if (body_b[i] != body_a[i]) Mark(body_phases, body_b[i], phase);
        }

        result->phase_offsets.assign(static_cast<size_t>(phase_count) + 1u, 0);
        for (const uint32_t phase : phases) ++result->phase_offsets[phase + 1];
        for (uint32_t i = 1; i <= phase_count; ++i)
            result->phase_offsets[i] += result->phase_offsets[i - 1];
        result->order.resize(constraint_count);
        std::vector<uint32_t> cursors(result->phase_offsets.begin(), result->phase_offsets.end() - 1);
        for (uint32_t i = 0; i < constraint_count; ++i)
            result->order[cursors[phases[i]]++] = i;
        *plan = result.release();
        return TKOM_OK;
    } catch (const std::bad_alloc&) {
        return TKOM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return TKOM_ERROR_INTERNAL;
    }
}

extern "C" TKOM_Result __cdecl TKOM_BulletRunConstraintBatches(
    TKOM_Scheduler* scheduler, const TKOM_BulletConstraintBatchPlan* plan,
    TKOM_BulletConstraintBatchFunction function, void* context) {
    if (!plan || !function) return TKOM_ERROR_INVALID_ARGUMENT;
    if (plan->phase_offsets.empty()) return TKOM_OK;
    for (size_t phase = 0; phase + 1 < plan->phase_offsets.size(); ++phase) {
        const uint32_t begin = plan->phase_offsets[phase];
        const uint32_t end = plan->phase_offsets[phase + 1];
        if (begin == end) continue;
        PhaseContext phase_context{plan, function, context, begin};
        const uint32_t count = end - begin;
        if (!scheduler || !TKOM_GetWorkerCount(scheduler)) {
            function(context, plan->order.data() + begin, count);
            continue;
        }
        const uint32_t chunk_count = (count + 31u) / 32u;
        try {
            std::vector<TKOM_TaskDesc> tasks(chunk_count);
            std::vector<ChunkContext> chunks(chunk_count);
            for (uint32_t i = 0; i < chunk_count; ++i) {
                chunks[i] = {&phase_context, i * 32u, std::min(count, (i + 1u) * 32u)};
                tasks[i] = {RunPhaseChunk, &chunks[i], TKOM_PRIORITY_NORMAL, 0};
            }
            TKOM_TaskGraph* graph = nullptr;
            const TKOM_Result submitted = TKOM_SubmitGraph(scheduler, tasks.data(), chunk_count,
                nullptr, 0, &graph);
            if (submitted != TKOM_OK) return submitted;
            const TKOM_Result waited = TKOM_WaitGraph(graph, UINT32_MAX);
            const TKOM_Result destroyed = TKOM_DestroyGraph(graph);
            if (waited != TKOM_OK) return waited;
            if (destroyed != TKOM_OK) return destroyed;
        } catch (const std::bad_alloc&) {
            return TKOM_ERROR_OUT_OF_MEMORY;
        } catch (...) {
            return TKOM_ERROR_INTERNAL;
        }
    }
    return TKOM_OK;
}

extern "C" uint32_t __cdecl TKOM_BulletConstraintBatchCount(
    const TKOM_BulletConstraintBatchPlan* plan) {
    return plan && !plan->phase_offsets.empty() ?
        static_cast<uint32_t>(plan->phase_offsets.size() - 1) : 0;
}

extern "C" void __cdecl TKOM_DestroyBulletConstraintBatches(
    TKOM_BulletConstraintBatchPlan* plan) {
    delete plan;
}

extern "C" TKOM_Result __cdecl TKOM_BulletBuildIslandPlan(
    const uint32_t* body_a, const uint32_t* body_b, uint32_t constraint_count,
    TKOM_BulletIslandPlan** plan) {
    if (!plan || (constraint_count && (!body_a || !body_b)) ||
        constraint_count > kMaximumConstraints) return TKOM_ERROR_INVALID_ARGUMENT;
    *plan = nullptr;
    try {
        auto result = std::make_unique<TKOM_BulletIslandPlan>();
        result->order.reserve(constraint_count);
        if (!constraint_count) {
            result->island_offsets.push_back(0);
            *plan = result.release();
            return TKOM_OK;
        }

        std::unordered_map<uint32_t, uint32_t> body_indices;
        body_indices.reserve(static_cast<size_t>(constraint_count) * 2u);
        std::vector<uint32_t> parent;
        std::vector<uint8_t> rank;
        parent.reserve(static_cast<size_t>(constraint_count) * 2u);
        rank.reserve(static_cast<size_t>(constraint_count) * 2u);
        const auto body_index = [&](uint32_t body) {
            const auto found = body_indices.find(body);
            if (found != body_indices.end()) return found->second;
            const uint32_t index = static_cast<uint32_t>(parent.size());
            body_indices.emplace(body, index);
            parent.push_back(index);
            rank.push_back(0);
            return index;
        };
        const auto find_root = [&](uint32_t value) {
            uint32_t root = value;
            while (parent[root] != root) root = parent[root];
            while (parent[value] != value) {
                const uint32_t next = parent[value];
                parent[value] = root;
                value = next;
            }
            return root;
        };
        const auto unite = [&](uint32_t left, uint32_t right) {
            uint32_t a = find_root(left);
            uint32_t b = find_root(right);
            if (a == b) return;
            if (rank[a] < rank[b]) std::swap(a, b);
            parent[b] = a;
            if (rank[a] == rank[b]) ++rank[a];
        };

        std::vector<uint32_t> roots(constraint_count);
        for (uint32_t i = 0; i < constraint_count; ++i) {
            const uint32_t a = body_index(body_a[i]);
            const uint32_t b = body_index(body_b[i]);
            unite(a, b);
            roots[i] = a;
        }

        std::unordered_map<uint32_t, uint32_t> island_indices;
        island_indices.reserve(constraint_count);
        std::vector<std::vector<uint32_t>> islands;
        for (uint32_t i = 0; i < constraint_count; ++i) {
            const uint32_t root = find_root(roots[i]);
            auto found = island_indices.find(root);
            uint32_t island = 0;
            if (found == island_indices.end()) {
                island = static_cast<uint32_t>(islands.size());
                island_indices.emplace(root, island);
                islands.emplace_back();
            } else {
                island = found->second;
            }
            islands[island].push_back(i);
        }
        result->island_offsets.reserve(islands.size() + 1u);
        result->island_offsets.push_back(0);
        for (const auto& island : islands) {
            result->order.insert(result->order.end(), island.begin(), island.end());
            result->island_offsets.push_back(static_cast<uint32_t>(result->order.size()));
        }
        *plan = result.release();
        return TKOM_OK;
    } catch (const std::bad_alloc&) {
        return TKOM_ERROR_OUT_OF_MEMORY;
    } catch (...) {
        return TKOM_ERROR_INTERNAL;
    }
}

extern "C" TKOM_Result __cdecl TKOM_BulletRunIslands(
    TKOM_Scheduler* scheduler, const TKOM_BulletIslandPlan* plan,
    TKOM_BulletIslandFunction function, void* context) {
    if (!plan || !function || plan->island_offsets.empty()) return TKOM_ERROR_INVALID_ARGUMENT;
    const uint32_t island_count = static_cast<uint32_t>(plan->island_offsets.size() - 1u);
    if (!island_count) return TKOM_OK;
    if (!scheduler || TKOM_GetWorkerCount(scheduler) < 2u || island_count < 2u) {
        try {
            for (uint32_t island = 0; island < island_count; ++island) {
                const uint32_t begin = plan->island_offsets[island];
                const uint32_t end = plan->island_offsets[island + 1u];
                function(context, island, plan->order.data() + begin, end - begin);
            }
            return TKOM_OK;
        } catch (...) {
            return TKOM_ERROR_INTERNAL;
        }
    }

    constexpr uint32_t kMaxGraphTasks = 100000u;
    for (uint32_t batch_begin = 0; batch_begin < island_count;) {
        const uint32_t batch_count = std::min(kMaxGraphTasks, island_count - batch_begin);
        try {
            std::vector<IslandTaskContext> contexts(batch_count);
            std::vector<TKOM_TaskDesc> tasks(batch_count);
            for (uint32_t i = 0; i < batch_count; ++i) {
                contexts[i] = {plan, function, context, batch_begin + i};
                tasks[i] = {RunIsland, &contexts[i], TKOM_PRIORITY_NORMAL, 0};
            }
            TKOM_TaskGraph* graph = nullptr;
            const TKOM_Result submitted = TKOM_SubmitGraph(scheduler, tasks.data(), batch_count,
                nullptr, 0, &graph);
            if (submitted != TKOM_OK) return submitted;
            const TKOM_Result waited = TKOM_WaitGraph(graph, UINT32_MAX);
            const TKOM_Result destroyed = TKOM_DestroyGraph(graph);
            if (waited != TKOM_OK) return waited;
            if (destroyed != TKOM_OK) return destroyed;
        } catch (const std::bad_alloc&) {
            return TKOM_ERROR_OUT_OF_MEMORY;
        } catch (...) {
            return TKOM_ERROR_INTERNAL;
        }
        batch_begin += batch_count;
    }
    return TKOM_OK;
}

extern "C" uint32_t __cdecl TKOM_BulletIslandCount(const TKOM_BulletIslandPlan* plan) {
    return plan && !plan->island_offsets.empty() ?
        static_cast<uint32_t>(plan->island_offsets.size() - 1u) : 0;
}

extern "C" void __cdecl TKOM_DestroyBulletIslandPlan(TKOM_BulletIslandPlan* plan) {
    delete plan;
}

extern "C" TKOM_Result __cdecl TKOM_BulletParallelFor(
    TKOM_Scheduler* scheduler, uint32_t begin, uint32_t end, uint32_t grain_size,
    TKOM_BulletParallelForFunction function, void* context) {
    return RunParallelFor(scheduler, begin, end, grain_size, function, context);
}

extern "C" TKOM_Result __cdecl TKOM_BulletParallelSum(
    TKOM_Scheduler* scheduler, uint32_t begin, uint32_t end, uint32_t grain_size,
    TKOM_BulletParallelSumFunction function, void* context, float* result) {
    return RunParallelSum(scheduler, begin, end, grain_size, function, context, result);
}
