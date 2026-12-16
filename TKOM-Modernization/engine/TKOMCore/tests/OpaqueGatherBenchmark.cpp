#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "OpaqueBatchGather.h"

#include <array>
#include <cstdint>
#include <cstdio>

int main() {
    constexpr uint32_t max_count = 4096;
    constexpr uint32_t repetitions = 200;
    using namespace tkom::render;
    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.worker_count = 4;
    config.flags = TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_RENDER, &scheduler) != TKOM_OK)
        return 1;
    LARGE_INTEGER frequency{};
    if (!QueryPerformanceFrequency(&frequency)) return 2;
    std::printf("workers=%u repetitions=%u; elapsed time, synthetic data\n",
        TKOM_GetWorkerCount(scheduler), repetitions);
    std::array<GatherKey, max_count> keys{};
    std::array<uint32_t, max_count> serial{}, parallel{};
    std::array<GatherRecord, max_count> input{}, output{};
    volatile uint32_t checksum = 0;
    for (uint32_t count : {1024u, 2048u, 4096u}) {
        for (uint32_t pattern = 0; pattern < 3; ++pattern) {
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t key = pattern == 0 ? 1u : pattern == 1 ? i % 13u : i;
                keys[i] = {key, 0, 0, 0, 54};
                input[i] = {i, i * 7u, i ^ 0x1234u};
            }
            const uint32_t reference = GatherCompatibleOrder(keys.data(), count, serial.data());
            uint32_t result = 0;
            if (GatherCompatibleOrderAdaptive(scheduler, keys.data(), count, parallel.data(), &result) != TKOM_OK ||
                result != reference) return 3;
            for (uint32_t i = 0; i < count; ++i) if (parallel[i] != serial[i]) return 4;
            LARGE_INTEGER start{}, end{};
            QueryPerformanceCounter(&start);
            for (uint32_t i = 0; i < repetitions; ++i) {
                if (GatherCompatibleOrder(keys.data(), count, serial.data())) {
                    for (uint32_t j = 0; j < count; ++j) output[j] = input[serial[j]];
                    checksum += output[count - 1].tail;
                }
            }
            QueryPerformanceCounter(&end);
            const double serial_us = double(end.QuadPart - start.QuadPart) * 1000000.0 /
                (double(frequency.QuadPart) * repetitions);
            QueryPerformanceCounter(&start);
            for (uint32_t i = 0; i < repetitions; ++i) {
                bool ready = false;
                if (PrepareGatherRecordsAdaptive(scheduler, keys.data(), input.data(), count,
                        parallel.data(), output.data(), &result, &ready) != TKOM_OK)
                    return 5;
                if (result) {
                    if (!ready) for (uint32_t j = 0; j < count; ++j) output[j] = input[parallel[j]];
                    checksum += output[count - 1].tail;
                }
            }
            QueryPerformanceCounter(&end);
            const double parallel_us = double(end.QuadPart - start.QuadPart) * 1000000.0 /
                (double(frequency.QuadPart) * repetitions);
            std::printf("n=%u pattern=%s serial=%.2fus adaptive=%.2fus ratio=%.2f\n", count,
                pattern == 0 ? "same" : pattern == 1 ? "interleaved" : "unique",
                serial_us, parallel_us, parallel_us / serial_us);
        }
    }
    if (ReleaseGatherWorkerGraphs(scheduler) != TKOM_OK) return 6;
    if (TKOM_DestroyScheduler(scheduler) != TKOM_OK) return 7;
    std::printf("checksum=%u\n", checksum);
    return 0;
}
