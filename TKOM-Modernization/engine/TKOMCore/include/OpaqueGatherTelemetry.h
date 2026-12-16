#pragma once

#include <cstdint>

namespace tkom::render {

constexpr uint32_t kOpaqueGatherTelemetryMagic = 0x544B4F47u;
constexpr uint32_t kOpaqueGatherTelemetryVersion = 4;
constexpr uint32_t kOpaqueGatherPublishInterval = 32;
constexpr uint32_t kOpaqueGatherStateSampleInterval = 32;

constexpr uint32_t OpaqueRejectedStateMask(uint32_t blend, uint32_t z, uint32_t zwrite, uint32_t stencil) {
    return (blend ? 1u : 0u) | (!z ? 2u : 0u) | (!zwrite ? 4u : 0u) | (stencil ? 8u : 0u);
}

constexpr bool PublishOpaqueFallback(uint32_t fallback_count) {
    return fallback_count % kOpaqueGatherPublishInterval == 0;
}

constexpr bool SampleOpaqueDeviceState(uint64_t rejected_before) {
    return rejected_before % kOpaqueGatherStateSampleInterval == 0;
}

struct OpaqueGatherTelemetry {
    uint32_t magic;
    uint32_t version;
    uint32_t struct_size;
    int32_t sequence;
    uint32_t enabled;
    uint32_t gathered_calls;
    uint32_t fallback_calls;
    uint32_t original_batches;
    uint32_t gathered_batches;
    uint32_t instances_moved;
    uint32_t draws_avoided;
    uint32_t gather_cpu_us;
    uint32_t worker_tasks;
    uint32_t worker_records;
    uint32_t render_consumed_records;
    uint32_t submission_saved_us;
    uint32_t parallel_candidate_lists;
    uint32_t reject_input;
    uint32_t reject_device_state;
    uint32_t reject_context;
    uint32_t reject_no_reorder;
    uint32_t reject_no_draw_savings;
    uint32_t reject_adaptive;
    uint32_t device_state_valid;
    uint32_t blend_enabled;
    uint32_t z_enabled;
    uint32_t z_write_enabled;
    uint32_t stencil_enabled;
    uint32_t reject_state_masks[16];
    uint32_t reject_state_unavailable;
    uint32_t reject_list;
    uint32_t reject_reentrant;
    uint32_t reject_count;
    uint32_t reject_record_range;
    uint32_t cache_no_reorder_hits;
    uint32_t cache_no_savings_hits;
    uint32_t cache_reordered_hits;
    uint32_t worker_prepared_consumed;
    uint32_t reject_sort_wait;
    uint32_t sort_wait_calls;
    uint32_t reject_material_unreadable;
    uint32_t reject_material_noninstanced;
    uint32_t reject_material_unverified;
    uint32_t reject_order_contract;
    uint32_t device_state_samples;
};

} // namespace tkom::render
