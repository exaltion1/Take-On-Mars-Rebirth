#include "OpaqueBatchGather.h"
#include "OpaqueGatherTelemetry.h"

#include <array>
#include <cstdio>

int main() {
    using tkom::render::GatherKey;
    using tkom::render::GatherCompatibleOrderAdaptive;
    using tkom::render::GatherCompatibleOrder;
    using tkom::render::GatherCacheDecision;
    using tkom::render::GatherOrderCache;
    using tkom::render::GatherRecord;
    using tkom::render::PassAllowsAdjacentGather;
    if (tkom::render::SetOpaqueBatchGather(reinterpret_cast<void*>(1), true) !=
        TKOM_ERROR_NOT_SUPPORTED) return 34;
    for (uint32_t count = 1; count <= 96; ++count) {
        const bool expected = count == 32 || count == 64 || count == 96;
        if (tkom::render::PublishOpaqueFallback(count) != expected) return 14;
    }
    for (uint32_t count = 0; count < 96; ++count) {
        const bool expected = count == 0 || count == 32 || count == 64;
        if (tkom::render::SampleOpaqueDeviceState(count) != expected) return 32;
    }
    if (tkom::render::SampleOpaqueDeviceState(UINT64_MAX) ||
        !tkom::render::SampleOpaqueDeviceState(UINT64_MAX - 31)) return 33;
    if (PassAllowsAdjacentGather(7) != true || PassAllowsAdjacentGather(1) || PassAllowsAdjacentGather(2))
        return 1;
    {
        GatherKey equal[5] = {{1, 2, 3, 4, 5}, {1, 2, 3, 4, 5}, {1, 2, 3, 4, 5},
                              {1, 2, 3, 4, 5}, {1, 2, 3, 4, 5}};
        uint32_t equal_order[5] = {9, 9, 9, 9, 9};
        if (GatherCompatibleOrder(equal, 0, equal_order) != 0 || equal_order[0] != 9 ||
            GatherCompatibleOrder(equal, 1, equal_order) != 0 || equal_order[0] != 0 ||
            GatherCompatibleOrder(equal, 5, equal_order) != 0) return 45;
        for (uint32_t i = 0; i < 5; ++i) if (equal_order[i] != i) return 46;
        for (unsigned field = 0; field < 5; ++field) {
            equal[2] = {1, 2, 3, 4, 5};
            if (field == 0) ++equal[2].key;
            if (field == 1) ++equal[2].flags;
            if (field == 2) ++equal[2].material;
            if (field == 3) ++equal[2].renderer;
            if (field == 4) ++equal[2].group_cap;
            if (GatherCompatibleOrder(equal, 5, equal_order) != 1 ||
                equal_order[0] != 0 || equal_order[1] != 1 || equal_order[2] != 3 ||
                equal_order[3] != 4 || equal_order[4] != 2) return 47;
        }
    }
    GatherKey keys[5] = {{2, 1}, {9, 1}, {2, 1}, {2, 4}, {9, 1}};
    uint32_t order[5]{};
    const uint32_t saved = GatherCompatibleOrder(keys, 5, order);
    if (saved == 0) return 2;
    if (order[0] != 0 || order[1] != 2 || order[2] != 1 || order[3] != 4 || order[4] != 3) return 3;
    if (tkom::render::EstimateGatherRunDraws(0, 0) != 0 ||
        tkom::render::EstimateGatherRunDraws(3, 0) != 3 ||
        tkom::render::EstimateGatherRunDraws(54, 54) != 1 ||
        tkom::render::EstimateGatherRunDraws(55, 54) != 2 ||
        tkom::render::EstimateGatherRunDraws(100, 100) != 2 ||
        tkom::render::EstimateGatherRunDraws(101, 100) != 3 ||
        tkom::render::EstimateGatherRunDraws(110, 55) != 4) return 27;
    GatherKey mixed[] = {{2, 1, 10, 20, 54}, {9, 1, 10, 20, 54}, {2, 1, 11, 20, 54}};
    uint32_t mixed_order[3]{};
    if (GatherCompatibleOrder(mixed, 3, mixed_order) != 0) return 28;
    for (uint32_t mask = 0; mask < 16; ++mask) {
        const uint32_t actual = tkom::render::OpaqueRejectedStateMask(
            mask & 1u, !(mask & 2u), !(mask & 4u), mask & 8u);
        if (actual != mask) return 15;
    }
    GatherOrderCache cache;
    int list = 0, other_list = 0;
    cache.Store(&list, keys, 5, 123, GatherCacheDecision::reordered, order, 5, 3, 4);
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::reordered ||
        cache.Before() != 5 || cache.After() != 3 || cache.Moved() != 4 || cache.Order()[1] != 2)
        return 16;
    if (cache.Find(&other_list, keys, 5, 123) != GatherCacheDecision::miss ||
        cache.Find(&list, keys, 4, 123) != GatherCacheDecision::miss ||
        cache.Find(&list, keys, 5, 124) != GatherCacheDecision::miss) return 17;
    keys[2].flags ^= 1;
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::miss) return 18;
    keys[2].flags ^= 1;
    ++keys[2].material;
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::miss) return 29;
    --keys[2].material;
    ++keys[2].renderer;
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::miss) return 30;
    --keys[2].renderer;
    ++keys[2].group_cap;
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::miss) return 31;
    --keys[2].group_cap;
    cache.Store(&list, keys, 5, 123, GatherCacheDecision::no_reorder, nullptr, 0, 0, 0);
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::no_reorder) return 19;
    keys[1].key ^= 1;
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::miss) return 20;
    keys[1].key ^= 1;
    cache.Clear();
    if (cache.Find(&list, keys, 5, 123) != GatherCacheDecision::miss) return 21;
    uint32_t small_order[5]{};
    uint32_t small_splits = 0;
    if (GatherCompatibleOrderAdaptive(nullptr, keys, 5, small_order, &small_splits) != TKOM_OK ||
        small_splits != saved) return 4;
    for (uint32_t i = 0; i < 5; ++i) if (small_order[i] != order[i]) return 5;

    TKOM_CpuTopology topology{};
    topology.struct_size = sizeof(topology);
    if (TKOM_GetCpuTopology(&topology) != TKOM_OK) return 6;
    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.worker_count = topology.recommended_workers < 4 ? topology.recommended_workers : 4;
    config.flags = TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_RENDER, &scheduler) != TKOM_OK) return 7;

    constexpr uint32_t count = 1024;
    std::array<GatherKey, count> large_keys{};
    std::array<uint32_t, count> serial_order{};
    std::array<uint32_t, count> adaptive_order{};
    std::array<GatherRecord, count> snapshot{};
    std::array<GatherRecord, count> prepared{};
    for (uint32_t i = 0; i < count; ++i) {
        large_keys[i] = {((i * 17u) ^ (i >> 3)) % 13u, ((i * 7u) ^ (i >> 5)) % 3u,
            i % 2u, i % 3u, 54u + i % 2u};
        snapshot[i] = {large_keys[i].key, i * 3u + 1u, i ^ 0xDEADBEEFu};
    }
    const uint32_t serial_splits = GatherCompatibleOrder(large_keys.data(), count, serial_order.data());
    for (uint32_t iteration = 0; iteration < 12; ++iteration) {
        uint32_t adaptive_splits = 0;
        if (GatherCompatibleOrderAdaptive(scheduler, large_keys.data(), count,
                adaptive_order.data(), &adaptive_splits) != TKOM_OK ||
            adaptive_splits != serial_splits || adaptive_order != serial_order) {
            tkom::render::ReleaseGatherWorkerGraphs(scheduler);
            TKOM_DestroyScheduler(scheduler);
            return 8;
        }
    }
    const uint32_t actual_workers = TKOM_GetWorkerCount(scheduler);
    for (uint32_t iteration = 0; iteration < 3; ++iteration) {
        for (auto& record : snapshot) ++record.tail;
        uint32_t splits = 0;
        bool ready = false;
        if (tkom::render::PrepareGatherRecordsAdaptive(scheduler, large_keys.data(), snapshot.data(),
                count, adaptive_order.data(), prepared.data(), &splits, &ready) != TKOM_OK ||
            splits != serial_splits || adaptive_order != serial_order || ready) return 22;
        if (ready) for (uint32_t i = 0; i < count; ++i) {
            const auto& expected = snapshot[serial_order[i]];
            if (prepared[i].key != expected.key || prepared[i].context != expected.context ||
                prepared[i].tail != expected.tail) return 23;
        }
    }
    {
        constexpr uint32_t max_count = 4096;
        std::array<GatherKey, max_count> test_keys{};
        std::array<uint32_t, max_count> expected_order{}, actual_order{};
        std::array<GatherRecord, max_count> input{}, output{};
        const uint32_t lengths[] = {1024, 1025, 2047, 4095, 4096};
        for (const uint32_t length : lengths) {
            for (uint32_t pattern = 0; pattern < 4; ++pattern) {
                for (uint32_t i = 0; i < length; ++i) {
                    const uint32_t key = pattern == 0 ? 1u :
                        pattern == 1 ? i :
                        pattern == 2 ? i % 7u : ((i * 193u) ^ (i >> 3)) % 47u;
                    test_keys[i] = {key, pattern == 3 ? i % 3u : 0u,
                        pattern == 3 ? i % 5u : 0u, 42u, 54u};
                    input[i] = {i, i ^ 0x12345678u, length - i};
                }
                const uint32_t expected_splits = GatherCompatibleOrder(
                    test_keys.data(), length, expected_order.data());
                uint32_t actual_splits = 0;
                bool ready = false;
                if (tkom::render::PrepareGatherRecordsAdaptive(scheduler, test_keys.data(),
                        input.data(), length, actual_order.data(), output.data(),
                        &actual_splits, &ready) != TKOM_OK ||
                    actual_splits != expected_splits) return 35;
                if (actual_workers >= 2 && length == max_count && expected_splits && !ready) return 36;
                if (length < max_count && ready) return 39;
                for (uint32_t i = 0; i < length; ++i) {
                    if (actual_order[i] != expected_order[i]) return 37;
                    if (ready) {
                        const auto& expected = input[expected_order[i]];
                        if (output[i].key != expected.key || output[i].context != expected.context ||
                            output[i].tail != expected.tail) return 38;
                    }
                }
            }
        }
    }
    bool invalid_ready = false;
    uint32_t invalid_splits = 0;
    if (tkom::render::PrepareGatherRecordsAdaptive(scheduler, large_keys.data(), nullptr, count,
            adaptive_order.data(), prepared.data(), &invalid_splits, &invalid_ready) != TKOM_ERROR_INVALID_ARGUMENT)
        return 24;
    if (tkom::render::PrepareGatherRecordsAdaptive(scheduler, large_keys.data(), snapshot.data(), count,
            adaptive_order.data(), snapshot.data(), &invalid_splits, &invalid_ready) != TKOM_ERROR_INVALID_ARGUMENT)
        return 26;
    if (tkom::render::ReleaseGatherWorkerGraphs(scheduler) != TKOM_OK) return 9;
    if (TKOM_DestroyScheduler(scheduler) != TKOM_OK) return 10;

    TKOM_SchedulerConfig two_config{};
    two_config.struct_size = sizeof(two_config);
    two_config.worker_count = 2;
    two_config.flags = TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    TKOM_Scheduler* two_workers = nullptr;
    if (TKOM_CreateSchedulerForFamily(&two_config, TKOM_WORKER_RENDER, &two_workers) != TKOM_OK) return 40;
    if (TKOM_GetWorkerCount(two_workers) >= 2) {
        constexpr uint32_t max_count = 4096;
        std::array<GatherKey, max_count> test_keys{};
        std::array<uint32_t, max_count> expected{}, actual{};
        std::array<GatherRecord, max_count> input{}, output{};
        for (uint32_t i = 0; i < max_count; ++i) {
            test_keys[i] = {i % 2048u, 0, 0, 0, 54};
            input[i] = {i, i * 5u, max_count - i};
        }
        const uint32_t expected_splits = GatherCompatibleOrder(test_keys.data(), max_count, expected.data());
        uint32_t actual_splits = 0;
        bool ready = false;
        if (tkom::render::PrepareGatherRecordsAdaptive(two_workers, test_keys.data(), input.data(),
                max_count, actual.data(), output.data(), &actual_splits, &ready) != TKOM_OK ||
            !ready || actual_splits != expected_splits || actual != expected) return 41;
        for (uint32_t i = 0; i < max_count; ++i) {
            const auto& record = input[expected[i]];
            if (output[i].key != record.key || output[i].context != record.context ||
                output[i].tail != record.tail) return 42;
        }
    }
    if (tkom::render::ReleaseGatherWorkerGraphs(two_workers) != TKOM_OK) return 43;
    if (TKOM_DestroyScheduler(two_workers) != TKOM_OK) return 44;

    TKOM_SchedulerConfig sequential_config{};
    sequential_config.struct_size = sizeof(sequential_config);
    sequential_config.flags = TKOM_SCHEDULER_SEQUENTIAL;
    TKOM_Scheduler* sequential = nullptr;
    if (TKOM_CreateScheduler(&sequential_config, &sequential) != TKOM_OK) return 11;
    uint32_t sequential_splits = 0;
    if (GatherCompatibleOrderAdaptive(sequential, large_keys.data(), count, adaptive_order.data(),
            &sequential_splits) != TKOM_OK ||
        sequential_splits != serial_splits || adaptive_order != serial_order) {
        TKOM_DestroyScheduler(sequential);
        return 12;
    }
    bool serial_ready = true;
    uint32_t serial_record_splits = 0;
    if (tkom::render::PrepareGatherRecordsAdaptive(sequential, large_keys.data(), snapshot.data(), count,
            adaptive_order.data(), prepared.data(), &serial_record_splits, &serial_ready) != TKOM_OK ||
        serial_ready || serial_record_splits != serial_splits || adaptive_order != serial_order) return 25;
    if (TKOM_DestroyScheduler(sequential) != TKOM_OK) return 13;
    std::printf("opaque gather: stable order verified across 12 adaptive runs (%u avoided splits)\n",
        serial_splits);
    return 0;
}
