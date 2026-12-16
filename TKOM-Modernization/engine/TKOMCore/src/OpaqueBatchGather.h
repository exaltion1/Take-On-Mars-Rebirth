#pragma once

#include "TKOMCore.h"

#include <cstdint>

namespace tkom::render {

// Retail DefaultPipeline pass ids observed at the group-builder calls.
// Pass 7 is entered with D3DRS_ALPHABLENDENABLE forced to 0 (device vtable
// +0xE4, state 27). Pass 2 skips the distance override inside RenderInstances.
// Passes 1, 3 and 6 are identified but not reordered: their blend/depth
// contract is not proven. Transparent order is left untouched.
enum PassId : uint32_t {
    kPassOpaqueBuckets = 1,
    kPassDepthSpecial = 2,
    kPassLoopSix = 3,
    kPassSingleList = 6,
    kPassUnblended = 7
};

inline bool PassAllowsAdjacentGather(uint32_t pass) {
    return pass == kPassUnblended;
}

// Instancing remains the material bit already required by the retail builder
// (material flags bit 21). This does not invent a shader. A material without
// that bit stays on the original per-object path.
inline bool MaterialAlreadyInstanced(uint32_t material_flags) {
    return ((material_flags >> 21) & 1u) != 0;
}

struct GatherKey {
    uint32_t key;
    uint32_t flags;
    uint32_t material;
    uint32_t renderer;
    uint32_t group_cap;
};

inline bool SameGatherKey(const GatherKey& a, const GatherKey& b) {
    return a.key == b.key && a.flags == b.flags && a.material == b.material &&
        a.renderer == b.renderer && a.group_cap == b.group_cap;
}

uint32_t EstimateGatherRunDraws(uint32_t count, uint32_t group_cap);

struct GatherRecord {
    uint32_t key;
    uint32_t context;
    uint32_t tail;
};

enum class GatherCacheDecision {
    miss, no_reorder, no_draw_savings, reordered
};

class GatherOrderCache {
public:
    GatherCacheDecision Find(const void* list, const GatherKey* keys, uint32_t count, uint64_t hash) const;
    void Store(const void* list, const GatherKey* keys, uint32_t count, uint64_t hash,
        GatherCacheDecision decision, const uint32_t* order, uint32_t before, uint32_t after, uint32_t moved);
    void Clear();
    const uint32_t* Order() const { return order_; }
    uint32_t Before() const { return before_; }
    uint32_t After() const { return after_; }
    uint32_t Moved() const { return moved_; }

private:
    const void* list_ = nullptr;
    uint64_t hash_ = 0;
    uint32_t count_ = 0;
    GatherCacheDecision decision_ = GatherCacheDecision::miss;
    uint32_t before_ = 0, after_ = 0, moved_ = 0;
    GatherKey keys_[4096]{};
    uint32_t order_[4096]{};
};

// Pulls later records with the same key and context flags next to the first
// occurrence. Relative order inside a group, and the order of first-seen
// groups, stay unchanged. Returns how many extra splits the original adjacent
// walk would have emitted.
uint32_t GatherCompatibleOrder(const GatherKey* keys, uint32_t count, uint32_t* order);
// For large lists, workers consume compact group-id and optional record snapshots.
// Call on one owner thread at a time; all input/output ranges must be disjoint.
// Release graphs before destroying the scheduler.
TKOM_Result GatherCompatibleOrderAdaptive(TKOM_Scheduler* scheduler, const GatherKey* keys,
    uint32_t count, uint32_t* order, uint32_t* avoided_splits);
TKOM_Result PrepareGatherRecordsAdaptive(TKOM_Scheduler* scheduler, const GatherKey* keys,
    const GatherRecord* snapshot, uint32_t count, uint32_t* order, GatherRecord* output,
    uint32_t* avoided_splits, bool* records_ready);
TKOM_Result ReleaseGatherWorkerGraphs(TKOM_Scheduler* scheduler);

TKOM_Result SetOpaqueBatchGather(void* verified_module, bool enabled);
TKOM_Result ReadOpaqueBatchGather(void* verified_module, uint32_t& enabled, uint32_t& gathered, uint32_t& fallbacks);
/* group 0: original batches, gathered batches, instances moved.
   group 1: estimated draws avoided at the 54 cap, gather elapsed microseconds, submission microseconds.
   Submission time stays zero until a real per-flush measurement exists. */
TKOM_Result ReadOpaqueGatherStats(uint32_t group, uint32_t& a, uint32_t& b, uint32_t& c);

} // namespace tkom::render
