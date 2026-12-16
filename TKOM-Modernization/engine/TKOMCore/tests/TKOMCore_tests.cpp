#include "../src/EnforceVmAddBatch.h"
#include "../src/BulletMaintenance.h"
#include "../src/RendererInstancePacking.h"
#include "../src/EnforceVmFrames.h"
#include <xmmintrin.h>
#include "../src/EnforceVmBlock.h"
#include "../src/CodePatchTransaction.h"
#include "../src/NativeJobOnce.h"
#include "../src/SpatialReference.h"
#include "TKOMCore.h"
#include <vector>
#include <windows.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <limits>
#include <memory>

namespace {
struct FanoutContext {
    std::atomic<int> gate{0};
    std::atomic<int> active{0};
    std::atomic<int> maximum_active{0};
    std::atomic<int> finished{0};
    std::atomic<int> dependency_errors{0};
};
struct GrowthContext {
    std::atomic<bool> root_started{false};
    std::atomic<bool> release_root{false};
    std::atomic<uint32_t> finished{0};
    std::atomic<int> active{0};
    std::atomic<int> maximum_active{0};
};
struct StepContext { std::atomic<int>* sequence; int expected; std::atomic<int>* errors; };
void __cdecl CountLog(int, const char*, void* raw) { static_cast<std::atomic<int>*>(raw)->fetch_add(1); }

void __cdecl RootTask(void* raw) {
    static_cast<FanoutContext*>(raw)->gate.store(1, std::memory_order_release);
}
void __cdecl FanoutTask(void* raw) {
    auto* c = static_cast<FanoutContext*>(raw);
    if (c->gate.load(std::memory_order_acquire) != 1) c->dependency_errors.fetch_add(1);
    int active = c->active.fetch_add(1) + 1;
    int observed = c->maximum_active.load();
    while (observed < active && !c->maximum_active.compare_exchange_weak(observed, active)) {}
    Sleep(2);
    c->active.fetch_sub(1);
    c->finished.fetch_add(1);
}
void __cdecl GrowthRootTask(void* raw) {
    auto* c = static_cast<GrowthContext*>(raw);
    c->root_started.store(true, std::memory_order_release);
    while (!c->release_root.load(std::memory_order_acquire)) Sleep(1);
}
void __cdecl GrowthTask(void* raw) {
    auto* c = static_cast<GrowthContext*>(raw);
    const int active = c->active.fetch_add(1) + 1;
    int observed = c->maximum_active.load();
    while (observed < active && !c->maximum_active.compare_exchange_weak(observed, active)) {}
    Sleep(1);
    c->active.fetch_sub(1);
    c->finished.fetch_add(1);
}
void __cdecl StepTask(void* raw) {
    auto* c = static_cast<StepContext*>(raw);
    const int value = c->sequence->fetch_add(1);
    if (value != c->expected) c->errors->fetch_add(1);
}
void __cdecl ThrowTask(void*) { throw 7; }
void __cdecl SlowTask(void*) { Sleep(50); }
int Fail(const char* message) { std::fprintf(stderr, "FAIL: %s\n", message); return 1; }

enum class PatchFaultKind : size_t { Read, Write, Protect, Query, Flush, Count };

struct FakePatchMemory {
    std::array<uint8_t, 5> bytes{0x55, 0x8B, 0xEC, 0x51, 0x53};
    uint32_t protection = 0x20;
    std::array<unsigned, static_cast<size_t>(PatchFaultKind::Count)> calls{};
    std::array<unsigned, static_cast<size_t>(PatchFaultKind::Count)> fail_at{};
    bool mutate_protection_on_failure = false;
    bool flushes_always_fail = false;
    size_t partial_write_size = 2;
    bool image_write_copy = false;
};

bool PatchFault(FakePatchMemory* memory, PatchFaultKind kind) {
    const size_t index = static_cast<size_t>(kind);
    return ++memory->calls[index] == memory->fail_at[index];
}

bool FakePatchRead(void* raw, void* target, uint8_t* bytes, size_t size) {
    auto* memory = static_cast<FakePatchMemory*>(raw);
    if (PatchFault(memory, PatchFaultKind::Read) || target != memory->bytes.data() ||
        size != memory->bytes.size()) return false;
    std::memcpy(bytes, memory->bytes.data(), size);
    return true;
}

bool FakePatchWrite(void* raw, void* target, const uint8_t* bytes, size_t size) {
    auto* memory = static_cast<FakePatchMemory*>(raw);
    if (target != memory->bytes.data() || size != memory->bytes.size()) return false;
    if (PatchFault(memory, PatchFaultKind::Write)) {
        std::memcpy(memory->bytes.data(), bytes,
            memory->partial_write_size < size ? memory->partial_write_size : size);
        return false;
    }
    std::memcpy(memory->bytes.data(), bytes, size);
    return true;
}

bool FakePatchProtect(void* raw, void* target, size_t size,
    uint32_t desired, uint32_t* previous) {
    auto* memory = static_cast<FakePatchMemory*>(raw);
    if (target != memory->bytes.data() || size != memory->bytes.size()) return false;
    if (previous) *previous = memory->protection;
    if (PatchFault(memory, PatchFaultKind::Protect)) {
        if (memory->mutate_protection_on_failure) memory->protection = desired;
        return false;
    }
    memory->protection = (memory->image_write_copy && desired == 0x40) ? 0x80 : desired;
    return true;
}

bool FakePatchQuery(void* raw, void* target, uint32_t* protection) {
    auto* memory = static_cast<FakePatchMemory*>(raw);
    if (PatchFault(memory, PatchFaultKind::Query) || target != memory->bytes.data() ||
        !protection) return false;
    *protection = memory->protection;
    return true;
}

bool FakePatchFlush(void* raw, void* target, size_t size) {
    auto* memory = static_cast<FakePatchMemory*>(raw);
    return !PatchFault(memory, PatchFaultKind::Flush) && !memory->flushes_always_fail &&
        target == memory->bytes.data() && size == memory->bytes.size();
}

bool PatchMemoryRestored(const FakePatchMemory& memory,
    const tkom::patch::Transaction<5>& transaction,
    const std::array<uint8_t, 5>& original) {
    return memory.bytes == original && memory.protection == 0x20 &&
        transaction.phase == tkom::patch::Phase::Clean && !transaction.initialized;
}

bool CheckCodePatchTransactions() {
    constexpr std::array<uint8_t, 5> original{0x55, 0x8B, 0xEC, 0x51, 0x53};
    constexpr std::array<uint8_t, 5> replacement{0xE9, 0x10, 0x20, 0x30, 0x40};
    const auto make_operations = [](FakePatchMemory& memory) {
        return tkom::patch::Operations{&memory, FakePatchRead, FakePatchWrite,
            FakePatchProtect, FakePatchQuery, FakePatchFlush, 0x40};
    };

    {
        // Image pages report PAGE_EXECUTE_WRITECOPY after a RWX request (live failure cause).
        FakePatchMemory memory;
        memory.image_write_copy = true;
        tkom::patch::Transaction<5> transaction;
        const auto operations = make_operations(memory);
        if (tkom::patch::Apply(transaction, memory.bytes.data(), original, replacement,
                operations) != tkom::patch::ApplyResult::Installed ||
            memory.bytes != replacement || !tkom::patch::Restore(transaction, operations) ||
            !PatchMemoryRestored(memory, transaction, original))
            return false;
    }

    for (size_t kind = 0; kind < static_cast<size_t>(PatchFaultKind::Count); ++kind) {
        for (unsigned fail_at = 1; fail_at <= 20; ++fail_at) {
            FakePatchMemory memory;
            memory.fail_at[kind] = fail_at;
            tkom::patch::Transaction<5> transaction;
            const auto operations = make_operations(memory);
            const auto result = tkom::patch::Apply(transaction, memory.bytes.data(),
                original, replacement, operations);
            if (result == tkom::patch::ApplyResult::RecoveryRequired) {
                if (!transaction.initialized ||
                    transaction.phase != tkom::patch::Phase::RecoveryRequired)
                    return false;
                memory.fail_at.fill(0);
                if (!tkom::patch::Restore(transaction, operations)) return false;
            } else if (result == tkom::patch::ApplyResult::Installed) {
                if (memory.bytes != replacement ||
                    transaction.phase != tkom::patch::Phase::Installed ||
                    !transaction.initialized)
                    return false;
                if (!tkom::patch::Restore(transaction, operations)) {
                    if (!transaction.initialized ||
                        transaction.phase != tkom::patch::Phase::RecoveryRequired)
                        return false;
                    memory.fail_at.fill(0);
                    if (!tkom::patch::Restore(transaction, operations)) return false;
                }
            } else if (result == tkom::patch::ApplyResult::Restored) {
                if (!PatchMemoryRestored(memory, transaction, original)) return false;
            } else if (transaction.initialized) {
                return false;
            }
            if (!PatchMemoryRestored(memory, transaction, original)) return false;
        }
    }

    for (size_t kind = 0; kind < static_cast<size_t>(PatchFaultKind::Count); ++kind) {
        for (unsigned offset = 1; offset <= 20; ++offset) {
            FakePatchMemory memory;
            tkom::patch::Transaction<5> transaction;
            const auto operations = make_operations(memory);
            if (tkom::patch::Apply(transaction, memory.bytes.data(),
                    original, replacement, operations) != tkom::patch::ApplyResult::Installed)
                return false;
            memory.fail_at[kind] = memory.calls[kind] + offset;
            const bool restored = tkom::patch::Restore(transaction, operations);
            if (!restored) {
                if (!transaction.initialized ||
                    transaction.phase != tkom::patch::Phase::RecoveryRequired)
                    return false;
                memory.fail_at.fill(0);
                if (!tkom::patch::Restore(transaction, operations)) return false;
            }
            if (!PatchMemoryRestored(memory, transaction, original)) return false;
        }
    }

    FakePatchMemory memory;
    memory.mutate_protection_on_failure = true;
    memory.fail_at[static_cast<size_t>(PatchFaultKind::Protect)] = 1;
    tkom::patch::Transaction<5> transaction;
    const auto operations = make_operations(memory);
    const auto applied = tkom::patch::Apply(transaction, memory.bytes.data(),
        original, replacement, operations);
    if (applied != tkom::patch::ApplyResult::Installed ||
        !tkom::patch::Restore(transaction, operations) ||
        !PatchMemoryRestored(memory, transaction, original))
        return false;

    FakePatchMemory mismatch;
    mismatch.bytes[2] ^= 0xFF;
    tkom::patch::Transaction<5> rejected;
    const auto mismatch_operations = make_operations(mismatch);
    if (tkom::patch::Apply(rejected, mismatch.bytes.data(), original,
            replacement, mismatch_operations) != tkom::patch::ApplyResult::Rejected ||
        rejected.initialized || mismatch.protection != 0x20)
        return false;

    FakePatchMemory uncertain;
    tkom::patch::Transaction<5> recoverable;
    const auto uncertain_operations = make_operations(uncertain);
    if (tkom::patch::Apply(recoverable, uncertain.bytes.data(), original,
            replacement, uncertain_operations) != tkom::patch::ApplyResult::Installed)
        return false;
    uncertain.bytes[2] = 0xCC;
    if (tkom::patch::Restore(recoverable, uncertain_operations) ||
        !recoverable.initialized ||
        recoverable.phase != tkom::patch::Phase::RecoveryRequired)
        return false;
    uncertain.bytes[2] = replacement[2];
    if (!tkom::patch::Restore(recoverable, uncertain_operations) ||
        !PatchMemoryRestored(uncertain, recoverable, original))
        return false;

    FakePatchMemory stabilized;
    stabilized.fail_at[static_cast<size_t>(PatchFaultKind::Flush)] = 1;
    stabilized.fail_at[static_cast<size_t>(PatchFaultKind::Write)] = 2;
    stabilized.partial_write_size = 0;
    tkom::patch::Transaction<5> retained;
    const auto stabilized_operations = make_operations(stabilized);
    if (tkom::patch::Apply(retained, stabilized.bytes.data(), original,
            replacement, stabilized_operations) !=
            tkom::patch::ApplyResult::RecoveryRequired ||
        !tkom::patch::StabilizeInstalled(retained, stabilized_operations) ||
        retained.phase != tkom::patch::Phase::Installed ||
        stabilized.bytes != replacement || stabilized.protection != 0x20 ||
        !tkom::patch::Restore(retained, stabilized_operations) ||
        !PatchMemoryRestored(stabilized, retained, original))
        return false;

    for (size_t kind = 0; kind < static_cast<size_t>(PatchFaultKind::Count); ++kind) {
        for (unsigned offset = 1; offset <= 16; ++offset) {
            FakePatchMemory stabilize_memory;
            tkom::patch::Transaction<5> stabilize_transaction;
            const auto stabilize_operations = make_operations(stabilize_memory);
            if (tkom::patch::Apply(stabilize_transaction, stabilize_memory.bytes.data(),
                    original, replacement, stabilize_operations) != tkom::patch::ApplyResult::Installed) {
                std::fprintf(stderr, "patch stabilize setup failed kind=%zu offset=%u\n", kind, offset);
                return false;
            }
            stabilize_memory.bytes[0] = original[0];
            stabilize_memory.protection = 0x40;
            stabilize_memory.fail_at[kind] = stabilize_memory.calls[kind] + offset;
            if (!tkom::patch::StabilizeInstalled(stabilize_transaction, stabilize_operations)) {
                if (!stabilize_transaction.initialized ||
                    stabilize_transaction.phase != tkom::patch::Phase::RecoveryRequired) {
                    std::fprintf(stderr, "patch stabilize lost state kind=%zu offset=%u\n", kind, offset);
                    return false;
                }
                stabilize_memory.fail_at.fill(0);
                if (!tkom::patch::Restore(stabilize_transaction, stabilize_operations)) {
                    std::fprintf(stderr, "patch stabilize restore failed kind=%zu offset=%u\n", kind, offset);
                    return false;
                }
            } else if (stabilize_memory.bytes != replacement || stabilize_memory.protection != 0x20 ||
                stabilize_transaction.phase != tkom::patch::Phase::Installed) {
                std::fprintf(stderr, "patch stabilize state mismatch kind=%zu offset=%u\n", kind, offset);
                return false;
            } else if (!tkom::patch::Restore(stabilize_transaction, stabilize_operations)) {
                if (!stabilize_transaction.initialized ||
                    stabilize_transaction.phase != tkom::patch::Phase::RecoveryRequired) {
                    std::fprintf(stderr, "patch stabilize removal lost state kind=%zu offset=%u\n", kind, offset);
                    return false;
                }
                stabilize_memory.fail_at.fill(0);
                if (!tkom::patch::Restore(stabilize_transaction, stabilize_operations)) {
                    std::fprintf(stderr, "patch stabilize removal retry failed kind=%zu offset=%u\n", kind, offset);
                    return false;
                }
            }
            if (!PatchMemoryRestored(stabilize_memory, stabilize_transaction, original)) {
                std::fprintf(stderr, "patch stabilize final state mismatch kind=%zu offset=%u\n", kind, offset);
                return false;
            }
        }
    }

    FakePatchMemory suspended;
    suspended.flushes_always_fail = true;
    suspended.fail_at[static_cast<size_t>(PatchFaultKind::Write)] = 2;
    suspended.partial_write_size = 0;
    tkom::patch::Transaction<5> held;
    const auto suspended_operations = make_operations(suspended);
    if (tkom::patch::Apply(held, suspended.bytes.data(), original,
            replacement, suspended_operations) !=
            tkom::patch::ApplyResult::RecoveryRequired ||
        tkom::patch::StabilizeInstalled(held, suspended_operations) ||
        !held.initialized || held.phase != tkom::patch::Phase::RecoveryRequired)
        return false;
    suspended.flushes_always_fail = false;
    return tkom::patch::Restore(held, suspended_operations) &&
        PatchMemoryRestored(suspended, held, original);
}

bool CheckLiveWorkerGrowth() {
    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.worker_count = 2;
    config.flags = TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateScheduler(&config, &scheduler) != TKOM_OK || !scheduler) return false;

    constexpr uint32_t fanout_count = 1024;
    GrowthContext context;
    std::vector<TKOM_TaskDesc> tasks(fanout_count + 1);
    std::vector<TKOM_TaskDependency> dependencies(fanout_count);
    tasks[0] = {GrowthRootTask, &context, TKOM_PRIORITY_HIGH, 0};
    for (uint32_t i = 0; i < fanout_count; ++i) {
        tasks[i + 1] = {GrowthTask, &context, i % 3, 0};
        dependencies[i] = {0, i + 1};
    }

    TKOM_TaskGraph* graph = nullptr;
    bool ok = TKOM_SubmitGraph(scheduler, tasks.data(), static_cast<uint32_t>(tasks.size()),
        dependencies.data(), static_cast<uint32_t>(dependencies.size()), &graph) == TKOM_OK;
    const ULONGLONG deadline = GetTickCount64() + 5000;
    while (ok && !context.root_started.load(std::memory_order_acquire) && GetTickCount64() < deadline)
        Sleep(1);
    ok = ok && context.root_started.load(std::memory_order_acquire);
    if (ok) ok = TKOM_SetWorkerCount(scheduler, 4) == TKOM_OK && TKOM_GetWorkerCount(scheduler) == 4;
    context.release_root.store(true, std::memory_order_release);
    if (graph && TKOM_WaitGraph(graph, 10000) != TKOM_OK) ok = false;
    ok = ok && context.finished.load() == static_cast<int>(fanout_count) &&
        context.maximum_active.load() >= 2;
    if (graph && TKOM_DestroyGraph(graph) != TKOM_OK) ok = false;
    if (TKOM_DestroyScheduler(scheduler) != TKOM_OK) ok = false;
    return ok;
}

bool CheckBulletMatrixAdapters(const wchar_t* game_root, const wchar_t* module_name,
    uintptr_t to_matrix_rva, uintptr_t to_transform_rva) {
    std::wstring engine_path(game_root);
    engine_path += L"\\";
    engine_path += module_name;
    HMODULE engine = LoadLibraryExW(engine_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!engine) return false;
    using NativeAdapter = void (__cdecl*)(float*, const float*);
    const auto native_to_matrix = reinterpret_cast<NativeAdapter>(
        reinterpret_cast<uint8_t*>(engine) + to_matrix_rva);
    const auto native_to_transform = reinterpret_cast<NativeAdapter>(
        reinterpret_cast<uint8_t*>(engine) + to_transform_rva);

    uint32_t state = 0x9E3779B9u;
    for (unsigned sample = 0; sample < 10000; ++sample) {
        float transform[16]{};
        float matrix[12]{};
        float expected_matrix[12]{};
        float actual_matrix[12]{};
        float expected_transform[16]{};
        float actual_transform[16]{};
        for (float& value : transform) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            std::memcpy(&value, &state, sizeof(value));
        }
        for (float& value : matrix) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            std::memcpy(&value, &state, sizeof(value));
        }
        native_to_matrix(expected_matrix, transform);
        if (TKOM_BulletTransformToMatrix43(transform, actual_matrix) != TKOM_OK ||
            std::memcmp(expected_matrix, actual_matrix, sizeof(actual_matrix)) != 0) {
            FreeLibrary(engine);
            return false;
        }
        native_to_transform(expected_transform, matrix);
        if (TKOM_BulletMatrix43ToTransform(matrix, actual_transform) != TKOM_OK ||
            std::memcmp(expected_transform, actual_transform, sizeof(actual_transform)) != 0) {
            FreeLibrary(engine);
            return false;
        }
    }
    FreeLibrary(engine);
    return TKOM_BulletTransformToMatrix43(nullptr, nullptr) == TKOM_ERROR_INVALID_ARGUMENT &&
        TKOM_BulletMatrix43ToTransform(nullptr, nullptr) == TKOM_ERROR_INVALID_ARGUMENT;
}

bool CheckBulletTransformOffsetAdapter(const wchar_t* game_root, const wchar_t* module_name,
    uintptr_t offset_rva) {
    std::wstring engine_path(game_root);
    engine_path += L"\\";
    engine_path += module_name;
    HMODULE engine = LoadLibraryExW(engine_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!engine) return false;
    using NativeAdapter = void (__cdecl*)(float*, const float*, const float*);
    const auto native = reinterpret_cast<NativeAdapter>(reinterpret_cast<uint8_t*>(engine) + offset_rva);
    uint32_t state = 0xA341316Cu;
    bool ok = true;
    for (unsigned sample = 0; sample < 10000 && ok; ++sample) {
        float transform[16]{};
        float offset[3]{};
        float expected[12]{};
        float actual[12]{};
        for (float& value : transform) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            value = static_cast<float>(static_cast<int32_t>(state % 2001u) - 1000) / 37.0f;
        }
        for (float& value : offset) {
            state ^= state << 13; state ^= state >> 17; state ^= state << 5;
            value = static_cast<float>(static_cast<int32_t>(state % 2001u) - 1000) / 37.0f;
        }
        native(expected, transform, offset);
        ok = TKOM_BulletTransformOffsetToMatrix43(transform, offset, actual) == TKOM_OK &&
            std::memcmp(expected, actual, sizeof(actual)) == 0;
    }
    FreeLibrary(engine);
    return ok && TKOM_BulletTransformOffsetToMatrix43(nullptr, nullptr, nullptr) == TKOM_ERROR_INVALID_ARGUMENT;
}

struct ConstraintBatchProbe {
    std::unique_ptr<std::atomic<uint32_t>[]> seen;
    uint32_t count = 0;
    std::atomic<uint32_t> visited{0};
};

void __cdecl CheckConstraintBatch(void* raw, const uint32_t* indices, uint32_t count) {
    auto& probe = *static_cast<ConstraintBatchProbe*>(raw);
    for (uint32_t i = 0; i < count; ++i) {
        probe.seen[indices[i]].fetch_add(1, std::memory_order_relaxed);
        probe.visited.fetch_add(1, std::memory_order_relaxed);
    }
}

bool CheckBulletConstraintBatchAdapter(TKOM_Scheduler* scheduler) {
    constexpr uint32_t count = 12;
    const uint32_t body_a[count] = {0, 2, 0, 4, 1, 6, 4, 8, 2, 10, 8, 12};
    const uint32_t body_b[count] = {1, 3, 2, 5, 3, 7, 6, 9, 7, 11, 10, 13};
    TKOM_BulletConstraintBatchPlan* plan = nullptr;
    if (TKOM_BulletBuildConstraintBatches(body_a, body_b, count, &plan) != TKOM_OK || !plan ||
        TKOM_BulletConstraintBatchCount(plan) < 2) {
        TKOM_DestroyBulletConstraintBatches(plan);
        return false;
    }
    ConstraintBatchProbe probe;
    probe.count = count;
    probe.seen = std::make_unique<std::atomic<uint32_t>[]>(count);
    for (uint32_t i = 0; i < count; ++i) probe.seen[i].store(0, std::memory_order_relaxed);
    bool ok = scheduler &&
        TKOM_BulletRunConstraintBatches(scheduler, plan, CheckConstraintBatch, &probe) == TKOM_OK &&
        probe.visited.load(std::memory_order_relaxed) == count;
    for (uint32_t i = 0; i < count; ++i)
        ok = ok && probe.seen[i].load(std::memory_order_relaxed) == 1;
    TKOM_DestroyBulletConstraintBatches(plan);
    return ok;
}

struct ParallelRangeProbe {
    std::unique_ptr<std::atomic<uint32_t>[]> seen;
};

void __cdecl CheckParallelRange(void* raw, uint32_t begin, uint32_t end) {
    auto& probe = *static_cast<ParallelRangeProbe*>(raw);
    for (uint32_t i = begin; i < end; ++i)
        probe.seen[i].fetch_add(1, std::memory_order_relaxed);
}

float __cdecl SumParallelRange(void*, uint32_t begin, uint32_t end) {
    float result = 0.0f;
    for (uint32_t i = begin; i < end; ++i) result += static_cast<float>(i + 1u);
    return result;
}

bool CheckBulletTaskSchedulerAdapter(TKOM_Scheduler* scheduler) {
    constexpr uint32_t count = 4097;
    ParallelRangeProbe probe;
    probe.seen = std::make_unique<std::atomic<uint32_t>[]>(count);
    for (uint32_t i = 0; i < count; ++i) probe.seen[i].store(0, std::memory_order_relaxed);
    if (!scheduler || TKOM_BulletParallelFor(scheduler, 0, count, 37,
        CheckParallelRange, &probe) != TKOM_OK) return false;
    for (uint32_t i = 0; i < count; ++i)
        if (probe.seen[i].load(std::memory_order_relaxed) != 1) return false;
    float sum = 0.0f;
    const float expected = static_cast<float>(count) * static_cast<float>(count + 1u) / 2.0f;
    if (TKOM_BulletParallelSum(scheduler, 0, count, 41, SumParallelRange, nullptr, &sum) != TKOM_OK ||
        sum != expected) return false;
    float serial = 0.0f;
    return TKOM_BulletParallelSum(nullptr, 0, count, 41, SumParallelRange, nullptr, &serial) == TKOM_OK &&
        serial == expected &&
        TKOM_BulletParallelFor(scheduler, count, count, 0, CheckParallelRange, &probe) ==
            TKOM_ERROR_INVALID_ARGUMENT;
}

struct IslandProbe {
    std::unique_ptr<std::atomic<uint32_t>[]> seen;
    std::atomic<uint32_t> callbacks{0};
};

void __cdecl CheckIsland(void* raw, uint32_t, const uint32_t* indices, uint32_t count) {
    auto& probe = *static_cast<IslandProbe*>(raw);
    probe.callbacks.fetch_add(1, std::memory_order_relaxed);
    for (uint32_t i = 0; i < count; ++i)
        probe.seen[indices[i]].fetch_add(1, std::memory_order_relaxed);
}

bool CheckBulletIslandAdapter(TKOM_Scheduler* scheduler) {
    constexpr uint32_t count = 7;
    const uint32_t body_a[count] = {1, 2, 10, 11, 20, 21, 22};
    const uint32_t body_b[count] = {2, 3, 11, 12, 21, 22, 23};
    TKOM_BulletIslandPlan* plan = nullptr;
    if (TKOM_BulletBuildIslandPlan(body_a, body_b, count, &plan) != TKOM_OK || !plan ||
        TKOM_BulletIslandCount(plan) != 3u) {
        TKOM_DestroyBulletIslandPlan(plan);
        return false;
    }
    IslandProbe probe;
    probe.seen = std::make_unique<std::atomic<uint32_t>[]>(count);
    for (uint32_t i = 0; i < count; ++i) probe.seen[i].store(0, std::memory_order_relaxed);
    bool ok = TKOM_BulletRunIslands(scheduler, plan, CheckIsland, &probe) == TKOM_OK &&
        probe.callbacks.load(std::memory_order_relaxed) == 3u;
    for (uint32_t i = 0; i < count; ++i)
        ok = ok && probe.seen[i].load(std::memory_order_relaxed) == 1u;
    TKOM_DestroyBulletIslandPlan(plan);
    TKOM_BulletIslandPlan* empty = nullptr;
    ok = ok && TKOM_BulletBuildIslandPlan(nullptr, nullptr, 0, &empty) == TKOM_OK &&
        TKOM_BulletIslandCount(empty) == 0u &&
        TKOM_BulletRunIslands(scheduler, empty, CheckIsland, &probe) == TKOM_OK;
    TKOM_DestroyBulletIslandPlan(empty);
    return ok;
}

bool CheckEnforceBranchHandler() {
    std::uint32_t code[4]{};
    void* target = nullptr;
    std::uint32_t taken = 0;
    constexpr std::int16_t displacements[] = {
        (std::numeric_limits<std::int16_t>::min)(), -257, -1, 0, 1, 257,
        (std::numeric_limits<std::int16_t>::max)()
    };
    for (unsigned flags = 0; flags < 256; ++flags) {
        for (const auto displacement : displacements) {
            if (TKOM_EnforceBranchIfFlagClear(static_cast<uint8_t>(flags), code,
                    displacement, &target, &taken) != TKOM_OK)
                return false;
            const auto base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(code));
            const auto expected = static_cast<std::uint32_t>(base +
                static_cast<std::uint32_t>(static_cast<std::int32_t>(displacement) * 4));
            if (reinterpret_cast<std::uintptr_t>(target) != expected ||
                taken != ((flags & 0x40u) == 0 ? 1u : 0u)) {
                return false;
            }
        }
    }
    return TKOM_EnforceBranchIfFlagClear(0, nullptr, 0, &target, &taken) == TKOM_ERROR_INVALID_ARGUMENT;
}

bool CheckEnforceControlSequences() {
    const uint8_t sequence[] = {
        2, 4, 3, 0, 0xff, 4, 0, 0, 0xff, 4, 0, 0,
        14, 4, 2, 0, 11, 4, 2, 0, 0xff, 4, 0, 0, 0xff, 4, 0, 0
    };
    TKOM_EnforceControlResult result{};
    if (TKOM_EnforceRunControlFlow(sequence, sizeof(sequence), 0, 0x40, 8, &result) != TKOM_OK ||
        result.instruction_offset != 24 || result.instructions_executed != 3 ||
        !result.stopped_on_unsupported_opcode)
        return false;
    if (TKOM_EnforceRunControlFlow(sequence, sizeof(sequence), 0, 0, 8, &result) != TKOM_OK ||
        result.instruction_offset != 20 || result.instructions_executed != 2 ||
        !result.stopped_on_unsupported_opcode)
        return false;

    const struct { uint8_t opcode; uint8_t flags; uint8_t taken; } cases[] = {
        {9, 0x00, 1}, {9, 0x01, 0}, {10, 0x00, 1}, {10, 0x40, 0},
        {11, 0x41, 1}, {11, 0x02, 0}, {12, 0x01, 1}, {12, 0x41, 0},
        {13, 0x40, 1}, {13, 0x41, 0}, {14, 0x00, 1}, {14, 0x40, 0}
    };
    for (const auto& test : cases) {
        const uint8_t instruction[] = {test.opcode, 4, 2, 0, 0xff, 4, 0, 0, 0xff, 4, 0, 0};
        if (TKOM_EnforceRunControlFlow(instruction, sizeof(instruction), 0,
                test.flags, 1, &result) != TKOM_OK ||
            result.instruction_offset != (test.taken ? 8u : 4u) || result.instructions_executed != 1)
            return false;
    }
    return true;
}
}

static bool CheckSpatialReference() {
    using namespace tkom::spatial;
    ReferenceTree tree;
    const Bounds left{{0, 0, 0}, {1, 1, 1}};
    const Bounds right{{4, 0, 0}, {5, 1, 1}};
    const auto a = tree.insert(left);
    const auto b = tree.insert(right);
    const auto root = tree.root();
    if (tree.node(root).child[0] != a || tree.node(root).child[1] != b ||
        tree.node(root).bounds.max[0] != 5)
        return false;
    tree.update(a, Bounds{{-4, 0, 0}, {-3, 1, 1}});
    if (tree.root() != root || tree.node(root).child[1] != a ||
        tree.node(root).bounds.min[0] != -4)
        return false;
    tree.erase(b);
    if (tree.root() != a || tree.node(a).parent != ReferenceTree::none)
        return false;
    tree.erase(a);
    return tree.root() == ReferenceTree::none;
}

#if defined(_M_IX86)
struct alignas(16) NativeSpatialNode {
    float min[4]{};
    float max[4]{};
    NativeSpatialNode* parent{};
    NativeSpatialNode* child[2]{};
    std::uint32_t opaque_2c{};
};
static_assert(sizeof(NativeSpatialNode) == 0x30);

struct NativeSpatialTree {
    NativeSpatialNode* root{};
    NativeSpatialNode* cache{};
    std::uint32_t opaque_08{};
    std::uint32_t leaf_count{};
    std::uint32_t opaque_10{};
};

static bool __fastcall NoDeferredPairs(unsigned* calls, void*) {
    ++calls[1];
    return false;
}

static bool CheckRetailParallelMaintenance(std::uintptr_t base) {
    constexpr unsigned leaf_count = 64;
    struct Fixture {
        NativeSpatialTree tree;
        uint32_t padding[3]{};
        NativeSpatialNode nodes[2 * leaf_count - 1];

        explicit Fixture(unsigned seed) {
            tree.root = nodes;
            tree.leaf_count = leaf_count;
            for (unsigned i = 0; i < std::size(nodes); ++i) {
                auto& node = nodes[i];
                if (i) node.parent = &nodes[(i - 1) / 2];
                if (i < leaf_count - 1) {
                    node.child[0] = &nodes[2 * i + 1];
                    node.child[1] = &nodes[2 * i + 2];
                } else {
                    node.child[0] = reinterpret_cast<NativeSpatialNode*>(i + 1);
                    for (unsigned axis = 0; axis < 3; ++axis) {
                        node.min[axis] = static_cast<float>((i * (11 + axis * 2) + seed) % 97);
                        node.max[axis] = node.min[axis] + 1.5f;
                    }
                }
            }
            for (unsigned i = leaf_count - 1; i > 0; --i) {
                auto& node = nodes[i - 1];
                for (unsigned axis = 0; axis < 3; ++axis) {
                    node.min[axis] = (std::min)(node.child[0]->min[axis], node.child[1]->min[axis]);
                    node.max[axis] = (std::max)(node.child[0]->max[axis], node.child[1]->max[axis]);
                }
            }
        }

        bool matches(const Fixture& reference, const NativeSpatialTree* actual_tree = nullptr,
            const NativeSpatialTree* expected_tree = nullptr) const {
            const auto index = [](const Fixture& fixture, const NativeSpatialNode* node) {
                return node ? node - fixture.nodes : ptrdiff_t{-1};
            };
            const auto& actual = actual_tree ? *actual_tree : tree;
            const auto& expected = expected_tree ? *expected_tree : reference.tree;
            if (actual.cache || expected.cache || actual.opaque_10 != expected.opaque_10 ||
                index(*this, actual.root) != index(reference, expected.root))
                return false;
            for (size_t i = 0; i < std::size(nodes); ++i) {
                const auto& left = nodes[i];
                const auto& right = reference.nodes[i];
                if (std::memcmp(left.min, right.min, sizeof(left.min)) ||
                    std::memcmp(left.max, right.max, sizeof(left.max)) ||
                    index(*this, left.parent) != index(reference, right.parent) ||
                    index(*this, left.child[1]) != index(reference, right.child[1]))
                    return false;
                if (left.child[1] ? index(*this, left.child[0]) != index(reference, right.child[0])
                                  : left.child[0] != right.child[0])
                    return false;
            }
            return true;
        }
    };

    using namespace tkom::bullet;
    const auto optimize = reinterpret_cast<OptimizeTree>(base + 0x34BF80);
    const auto* free_count = reinterpret_cast<volatile const uint32_t*>(base + 0x4F1178);
    const auto* alloc_count = reinterpret_cast<volatile const uint32_t*>(base + 0x4F117C);
    const uint32_t original_frees = *free_count, original_allocations = *alloc_count;
    const uint32_t original_control = _mm_getcsr();
    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    // One fixed-tree worker and the dynamic-tree owner.
    config.worker_count = 1;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_PHYSICS, &scheduler) != TKOM_OK)
        return false;

    Fixture serial_dynamic(3), serial_fixed(9), parallel_dynamic(3), parallel_fixed(9);
    TKOM_TaskGraph* task = nullptr;
    bool ok = !TryMaintainTrees(scheduler, &task, optimize, &parallel_dynamic.tree, 31,
        &parallel_fixed.tree, 31) && parallel_dynamic.matches(serial_dynamic) &&
        parallel_fixed.matches(serial_fixed) && !task;
    parallel_fixed.tree.cache = &parallel_fixed.nodes[7];
    ok = ok && !TryMaintainTrees(scheduler, &task, optimize, &parallel_dynamic.tree, 48,
        &parallel_fixed.tree, 48) && !task;
    parallel_fixed.tree.cache = nullptr;
    // The retail mission commonly gives the dynamic tree one pass while the
    // fixed tree receives the large maintenance budget.  There is no useful
    // overlap at this boundary: the collide walk immediately consumes both
    // trees, so the optimized path must leave this small/serial case native.
    Fixture low_serial_dynamic(3), low_serial_fixed(9), low_parallel_dynamic(3), low_parallel_fixed(9);
    optimize(&low_serial_dynamic.tree, 1);
    optimize(&low_serial_fixed.tree, 48);
    _mm_setcsr(original_control);
    ok = ok && !TryMaintainTrees(scheduler, &task, optimize, &low_parallel_dynamic.tree, 1,
        &low_parallel_fixed.tree, 48);
    TKOM_TaskGraph* previous_task = nullptr;
    for (unsigned step = 0; step < 32 && ok; ++step) {
        const uint32_t mode = 0x1f80u | ((step % 4) << 13);
        const int32_t dynamic_passes = 32 + static_cast<int32_t>(step);
        const int32_t fixed_passes = 48 - static_cast<int32_t>(step % 8);
        _mm_setcsr(mode);
        optimize(&serial_dynamic.tree, dynamic_passes);
        optimize(&serial_fixed.tree, fixed_passes);
        const uint32_t expected_control = _mm_getcsr();
        _mm_setcsr(mode);
        ok = TryMaintainTrees(scheduler, &task, optimize, &parallel_dynamic.tree, dynamic_passes,
            &parallel_fixed.tree, fixed_passes) && (!previous_task || task == previous_task) &&
            _mm_getcsr() == expected_control && parallel_dynamic.matches(serial_dynamic) &&
            parallel_fixed.matches(serial_fixed);
        previous_task = task;
    }
    _mm_setcsr(original_control);
    if (task) ok = TKOM_DestroyGraph(task) == TKOM_OK && ok;
    ok = TKOM_DestroyScheduler(scheduler) == TKOM_OK && ok;
    ok = ok && *free_count == original_frees && *alloc_count == original_allocations;
    if (ok) std::puts("Retail Bullet: 32 paired maintenance batches match serial topology, AABBs and MXCSR; zero native allocations or frees");
    if (!ok) return false;

    struct Broadphase {
        alignas(4) uint8_t bytes[0xA0]{};
        void Set(uint32_t offset, const void* value, size_t size) {
            std::memcpy(bytes + offset, value, size);
        }
        const NativeSpatialTree* Tree(uint32_t offset) const {
            return reinterpret_cast<const NativeSpatialTree*>(bytes + offset);
        }
    };
    auto* module = reinterpret_cast<void*>(base);
    using NativePairStep = void (__thiscall*)(void*, void*);
    const auto* pair_slot = reinterpret_cast<NativePairStep volatile const*>(base + 0x3D69DC);
    const auto original = *pair_slot;
    void* cache_vtable[14]{};
    cache_vtable[13] = reinterpret_cast<void*>(&NoDeferredPairs);
    struct Cache { void** vtable; unsigned calls; };
    Cache serial_cache{cache_vtable, 0}, parallel_cache{cache_vtable, 0};
    const auto make_broadphase = [](Fixture& dynamic, Fixture& fixed, Cache& cache) {
        Broadphase instance;
        auto* pointer = &cache;
        const int32_t fixed_budget = 100;
        const int32_t fixed_percentage = 75;
        const int32_t dynamic_percentage = 62;
        instance.Set(0x04, &dynamic.tree, sizeof(dynamic.tree));
        instance.Set(0x2C, &fixed.tree, sizeof(fixed.tree));
        instance.Set(0x60, &pointer, sizeof(pointer));
        instance.Set(0x6C, &fixed_percentage, sizeof(fixed_percentage));
        instance.Set(0x70, &dynamic_percentage, sizeof(dynamic_percentage));
        instance.Set(0x7C, &fixed_budget, sizeof(fixed_budget));
        return instance;
    };
    auto serial = make_broadphase(serial_dynamic, serial_fixed, serial_cache);
    auto parallel = make_broadphase(parallel_dynamic, parallel_fixed, parallel_cache);
    using Process = void (__thiscall*)(void*, void**, unsigned, void**, unsigned, int);
    auto* island_slot = reinterpret_cast<Process volatile*>(base + 0x3D7154);
    const auto old_island = *island_slot;
    static unsigned delegated_rows;
    static TKOM_Scheduler* row_pool;
    TKOM_SchedulerConfig row_cfg{};
    row_cfg.struct_size=sizeof(row_cfg);
    row_cfg.worker_count=1;
    if (TKOM_CreateScheduler(&row_cfg,&row_pool)!=TKOM_OK) return false;
    const auto borrow_rows=[](tkom::NativePoolTask task,void* arg){
        if (!row_pool || !task(row_pool,arg)) return tkom::NativePoolResult::unavailable;
        ++delegated_rows;
        return tkom::NativePoolResult::eligible;
    };
    if (SetBroadphaseMaintenance(module, true,borrow_rows) != TKOM_OK) return false;
    {
        using Iterate=float(__thiscall*)(void*,void*,int,void*,int,void*,int,void*,void*,void*);
        auto native=reinterpret_cast<Iterate>(base+0x359B30);
        auto replacement=*reinterpret_cast<Iterate volatile*>(base+0x3D6FC0);
        struct alignas(16) State {
            float bodies[336][128];
            float rows[2048][48];
        };
        static State state, initial, expected;
        for (int shared : {0,1,2,3,4,6,3,5,7,9,8}) {
            std::memset(&state,0,sizeof(state));
            for(auto& body:state.bodies) body[120]=1.f;
            for(unsigned i=0;i<2048;++i){
                auto& row=state.rows[i];
                unsigned index=(i>=(shared==2 ? 900u:1024u))*8+(i%4)*2;
                if(shared==4) index=0;
                float* endpoints[]={state.bodies[shared==1 && i==1024 ? 0:index],state.bodies[index+1]};
                std::memcpy(row+32,endpoints,sizeof(endpoints));
                row[4]=1.f; row[29]=0.2f; row[35]=0.25f; row[36]=0.1f;
                row[37]=-10.f; row[38]=10.f;
            }
            initial=state;
            alignas(16) unsigned solver[64]{}, info[32]{};
            solver[0]=static_cast<unsigned>(base+0x3D6FA0);
            solver[7]=2048;
            solver[9]=reinterpret_cast<unsigned>(state.rows);
            info[5]=3; info[15]=0x100;
            unsigned order[110]{},friction[110]{};
            if(shared>=7) {
                solver[7]=330;
                info[5]=10;
                for(unsigned j=0;j<330;++j) {
                    float* ends[]={state.bodies[j],state.bodies[(shared==8 && j==329)?0:j+1]};
                    if(shared==9 && j==329) {
                        ends[0]=state.bodies[0];
                        ends[1]=state.bodies[1];
                    }
                    std::memcpy(&state.rows[j][32],ends,sizeof(ends));
                    state.rows[j][35]=float(j%23+1)/32.f;
                }
                initial=state;
            } else if(shared>=3) {
                solver[7]=110;
                solver[2]=solver[12]=110;
                solver[4]=reinterpret_cast<unsigned>(&state.rows[110]);
                solver[14]=reinterpret_cast<unsigned>(&state.rows[220]);
                solver[19]=reinterpret_cast<unsigned>(order);
                solver[24]=reinterpret_cast<unsigned>(friction);
                info[5]=10;
                if(shared==5) info[5]=4;
                for(unsigned j=0;j<110;++j) {
                    order[j]=109-j;
                    friction[j]=(j*3)%110;
                    std::memcpy(&state.rows[220+j][31],&j,4);
                    state.rows[220+j][28]=0.6f;
                    state.rows[110+j][35]=0.8f;
                }
                initial=state;
            }
            const auto execute=[&](Iterate fn){
                return fn(solver,nullptr,0,nullptr,0,nullptr,0,info,nullptr,nullptr);
            };
            const auto saved=_mm_getcsr();
            const float ref=execute(native);
            const auto flags=_mm_getcsr();
            expected=state;
            state=initial;
            delegated_rows=0;
            uint32_t before=0,after=0,unused1=0,unused2=0;
            ReadBroadphaseReasons(2,before,unused1,unused2);
            _mm_setcsr(saved);
            const float actual=execute(replacement);
            const auto got=_mm_getcsr();
            ReadBroadphaseReasons(2,after,unused1,unused2);
            ok=ok && after-before==delegated_rows;
            uint32_t scalar=0,smallGroups=0,maximum=0;
            ReadBroadphaseReasons(3,scalar,smallGroups,maximum);
            ok=ok && maximum>=2048;
            _mm_setcsr(saved);
            std::printf("Solver SIMD shared=%d delegated=%u impulse=%g velocity=%g\n",
                shared,delegated_rows,state.rows[0][24],state.bodies[0][112]);
            // Case 6 reuses the failed shape with independent endpoints.
            // Skip exactly one attempt, then require a fresh successful solve.
            const unsigned wanted=(shared==3 || shared==7 || shared==9) ? 1u : shared>=4 || shared==1 ? 0u : 3u;
            if(shared>=7) {
                uint32_t chains=0;
                ReadBroadphaseReasons(6,chains,unused1,unused2);
                ok=ok && chains==(shared==7?1u:66u);
            }
            ok=ok && ref==actual && flags==got && delegated_rows==wanted &&
                state.rows[0][24]!=0 && state.bodies[0][112]!=0 &&
                !std::memcmp(&state,&expected,sizeof(state));
            if(shared==7) {
                LARGE_INTEGER hz{},a{},b{};
                QueryPerformanceFrequency(&hz);
                auto measure=[&](Iterate fn) {
                    long long ticks=0;
                    for(unsigned k=0;k<64;++k) {
                        state=initial;
                        QueryPerformanceCounter(&a);
                        execute(fn);
                        QueryPerformanceCounter(&b);
                        ticks+=b.QuadPart-a.QuadPart;
                        if(std::memcmp(&state,&expected,sizeof(state))) ok=false;
                    }
                    return ticks*1e6/hz.QuadPart/64;
                };
                const double baseline=measure(native);
                std::printf("Chain 330x10 retail %.2f us pipelined %.2f us\n",baseline,measure(replacement));
            }
        }
    }
    TKOM_DestroyScheduler(row_pool);
    row_pool=nullptr;
    const auto fast_island = *island_slot;
    ok = ok && fast_island != old_island;
    {
        struct Array { unsigned unused, count, capacity; void** data; unsigned owner; };
        struct Solver {
            void** table;
            unsigned calls;
            std::array<unsigned, 10> args;
            static float __fastcall Solve(Solver* self, void*, unsigned a, unsigned b,
                unsigned c, unsigned d, unsigned e, unsigned f, unsigned g, unsigned h, unsigned i, unsigned j) {
                ++self->calls;
                self->args = {a,b,c,d,e,f,g,h,i,j};
                return 0.f;
            }
        };
        void* table[]{nullptr, nullptr, reinterpret_cast<void*>(&Solver::Solve)};
        Solver solver{table, 0, {}};
        constexpr unsigned size = 1024;
        std::vector<std::array<int, 43>> bodies(size + 1);
        std::vector<std::array<void*, 7>> constraints(size);
        std::vector<void*> refs(size), queue(size);
        bodies[size][42] = -1;
        for (unsigned i = 0; i < size; ++i) {
            bodies[i][42] = ((i * 197) % 97) * 2;
            constraints[i][5] = bodies[i % 3 ? i : size].data();
            constraints[i][6] = bodies[i].data();
            refs[i] = constraints[i].data();
        }
        auto* sorted = reinterpret_cast<Array*>(base + 0x515AD0);
        const auto saved_array = *sorted;
        *sorted = {0, size, size, refs.data(), 0};
        using Sort = void (__thiscall*)(Array*, unsigned, int, int);
        reinterpret_cast<Sort>(base + 0x31E1C0)(sorted, 0, 0, size-1);
        unsigned info[32]{};
        void* body_list[]{bodies[0].data()}, *contacts[]{bodies[1].data()};
        void* scratch[4]{};
        Array b{0,0,2,scratch,0}, c{0,0,2,scratch+2,0}, q{0,0,size,queue.data(),0};
        void* callback[]{reinterpret_cast<void*>(base + 0x3D7150), info, &solver, refs.data(),
            reinterpret_cast<void*>(size), body_list, contacts, &q, &b, &c, &q};
        for (unsigned minimum : {1u, 4096u}) {
            info[17] = minimum;
            for (int tag = -1; tag < 200; ++tag) {
                const auto invoke = [&](Process process) {
                    b.count = c.count = q.count = 0;
                    solver.calls = 0;
                    solver.args.fill(0);
                    std::memset(scratch, 0, sizeof(scratch));
                    process(callback, body_list, 1, contacts, tag % 3 ? 1u : 0u, tag);
                };
                invoke(old_island);
                auto expected = solver;
                const auto nb = b.count, nc = c.count, nq = q.count;
                const std::vector<void*> ordered(queue.begin(), queue.begin() + nq);
                std::fill(queue.begin(), queue.end(), nullptr);
                invoke(fast_island);
                ok = ok && solver.calls == expected.calls && solver.calls <= 1 &&
                    solver.args == expected.args && b.count == nb && c.count == nc && q.count == nq &&
                    std::equal(ordered.begin(), ordered.end(), queue.begin()) &&
                    (!nb || scratch[0] == body_list[0]) && (!nc || scratch[2] == contacts[0]);
            }
        }
        info[17] = 1;
        const auto measure = [&](Process fn) {
            LARGE_INTEGER a{}, z{}, freq{};
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&a);
            for (int i = 0; i < 2048; ++i) fn(callback, body_list, 1, contacts, 1, i % 200);
            QueryPerformanceCounter(&z);
            return (z.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart;
        };
        const auto baseline = measure(old_island);
        std::printf("Bullet island lookup x2048 with 1024 constraints, retail %.3f ms, Rebirth %.3f ms\n",
            baseline, measure(fast_island));
        *sorted = saved_array;
        if (ok) std::puts("Retail Bullet island callback: 402 exact immediate or buffered constraint ranges and solver argument checks");
    }
    for (unsigned step = 0; step < 5; ++step) {
        original(&serial, nullptr);
        (*pair_slot)(&parallel, nullptr);
        ok = ok && parallel_dynamic.matches(serial_dynamic, parallel.Tree(4), serial.Tree(4)) &&
            parallel_fixed.matches(serial_fixed, parallel.Tree(0x2C), serial.Tree(0x2C)) &&
            !std::memcmp(serial.bytes + 0x64, parallel.bytes + 0x64, sizeof(serial.bytes) - 0x64);
    }
    uint32_t enabled = 0, observed = 0, submitted = 0;
    ok = ok && ReadBroadphaseMaintenance(module, enabled, observed, submitted) == TKOM_OK &&
        enabled == 1 && observed == 5 && submitted == 3 && serial_cache.calls == 5 && parallel_cache.calls == 5;
    ok = SetBroadphaseMaintenance(module, false) == TKOM_OK && *pair_slot == original &&
        *island_slot == old_island && ok;
    if (ok) std::puts("Retail Bullet: virtual broadphase replacement matches 3 delegated and 2 fallback steps, deferred callback and restore");
    return ok;
}

namespace {
struct RenderDeviceProbe {
    void** vtable;
    std::vector<uint32_t> calls;
};

HRESULT __stdcall RecordConstants(RenderDeviceProbe* device, unsigned start,
    const void* values, unsigned registers) {
    device->calls.insert(device->calls.end(), {94u, start, registers});
    const size_t offset = device->calls.size();
    device->calls.resize(offset + static_cast<size_t>(registers) * 4);
    std::memcpy(device->calls.data() + offset, values, static_cast<size_t>(registers) * 16);
    return S_OK;
}

HRESULT __stdcall RecordFrequency(RenderDeviceProbe* device, unsigned stream, unsigned value) {
    device->calls.insert(device->calls.end(), {102u, stream, value});
    return S_OK;
}

HRESULT __stdcall RecordDraw(RenderDeviceProbe* device, unsigned type, int base_vertex,
    unsigned minimum, unsigned count, unsigned first, unsigned primitives) {
    device->calls.insert(device->calls.end(), {82u, type, static_cast<unsigned>(base_vertex),
        minimum, count, first, primitives});
    return S_OK;
}
}

static bool CheckRetailVisibility(std::uintptr_t base) {
    using Fn = unsigned (__thiscall*)(void*, const void*, const void*, unsigned, unsigned, unsigned*);
    auto* module = reinterpret_cast<void*>(base);
    auto target = [base] {
        uint32_t relative = 0;
        std::memcpy(&relative, reinterpret_cast<void*>(base + 0xe9d23), sizeof(relative));
        return reinterpret_cast<Fn>(base + 0xe9d27 + relative);
    };
    const auto original = target();
    if (original != reinterpret_cast<Fn>(base + 0xec170) ||
        tkom::render::SetInstancePacking(module, true) != TKOM_OK) return false;
    const auto fast = target();
    unsigned pipeline[128]{}, visual[3]{}, entity[32]{};
    auto* box = reinterpret_cast<float*>(entity + 11);
    auto* plane = reinterpret_cast<float*>(pipeline + 19);
    auto* second = reinterpret_cast<float*>(pipeline + 53);
    uint32_t seed = 78;
    auto sample = [&] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<int32_t>(seed) * 0x1.0p-30f;
    };
    const auto saved = _mm_getcsr();
    bool ok = fast != original;
    unsigned returns[5]{};
    for (unsigned i = 0; i < 16384 && ok; ++i) {
        pipeline[0x44 / 4] = i % 9;
        pipeline[0xcc / 4] = (i / 9) % 9;
        pipeline[0x154 / 4] = seed & 0x3ff;
        pipeline[0x1cc / 4] = i & 1;
        entity[0x28 / 4] = i % 7 ? reinterpret_cast<uint32_t>(visual) : 0;
        entity[0x18 / 4] = i & 2 ? 0x400 : 0;
        visual[2] = i & 4 ? 0x80000 : 0;
        for (int j = 0; j < 3; ++j) {
            box[j] = sample();
            box[j+3] = box[j] + (i % 5 ? 2.5f : 0.f);
        }
        for (int j = 0; j < 32; ++j) {
            plane[j] = sample();
            second[j] = sample();
        }
        if (!(i % 17)) std::memset(plane, 0, 128);
        if (!(i % 29)) plane[0] = 0x1p-130f;
        unsigned a = ~0u, b = 0;
        const auto mode = 0x1f80 | ((i % 4) << 13) | (i & 16 ? 0x8040 : 0);
        _mm_setcsr(mode);
        const auto expected = original(module, pipeline, entity, 2, i & 8, &a);
        const auto flags = _mm_getcsr();
        _mm_setcsr(mode);
        const auto actual = fast(module, pipeline, entity, 2, i & 8, &b);
        if (actual != expected || a != b || flags != _mm_getcsr() || actual > 4) {
            std::printf("Visibility mismatch i=%u result %u/%u mask %x/%x csr %x/%x\n",
                i, expected, actual, a, b, flags, _mm_getcsr());
            ok = false;
        } else ++returns[actual];
    }
    _mm_setcsr(saved);
    // Same visible box, six axis planes. Time the retail CALL target and its
    // replacement without a device or any scheduler overhead.
    pipeline[0x44 / 4] = pipeline[0xcc / 4] = 6;
    pipeline[0x154 / 4] = 63;
    visual[2] = 0x80000;
    entity[0x28 / 4] = reinterpret_cast<uint32_t>(visual);
    for (unsigned j = 0; j < 6; ++j) {
        box[j] = j < 3 ? -1.f : 1.f;
        for (unsigned axis = 0; axis < 4; ++axis)
            plane[j*4+axis] = second[j*4+axis] = axis == 3 ? -5.f :
                axis == j/2 ? (j%2 ? -1.f : 1.f) : 0.f;
    }
    for (unsigned dual : {0u, 1u}) {
        pipeline[0x1cc / 4] = dual;
        const auto measure = [&](Fn fn) {
            LARGE_INTEGER a{}, b{}, freq{};
            QueryPerformanceFrequency(&freq);
            unsigned mask = 0;
            QueryPerformanceCounter(&a);
            for (unsigned j = 0; j < 100000; ++j) fn(module, pipeline, entity, 2, 1, &mask);
            QueryPerformanceCounter(&b);
            return (b.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart;
        };
        const auto baseline = measure(original);
        std::printf("Visibility x100000 dual=%u retail %.3f ms, Rebirth %.3f ms\n", dual, baseline, measure(fast));
    }
    _mm_setcsr(saved);
    if (tkom::render::SetInstancePacking(module, false) != TKOM_OK || target() != original) return false;
    if (ok) std::printf("Retail World::IsVisible: 16384 exact results, masks, MXCSR (2=%u 3=%u 4=%u) and CALL restore\n",
        returns[2], returns[3], returns[4]);
    return ok && returns[2] && returns[3] && returns[4];
}

static bool CheckRetailBounds(std::uintptr_t base) {
    using Fn = void* (__thiscall*)(void*, void*, const float*, unsigned);
    auto* slot = reinterpret_cast<Fn volatile*>(base + 0x39F748);
    const auto original = *slot;
    auto* module = reinterpret_cast<void*>(base);
    if (tkom::render::SetInstancePacking(module, true) != TKOM_OK) return false;
    const auto fast = *slot;
    const unsigned saved = _mm_getcsr();
    float mesh[20]{}, m[12]{};
    void* instance[]{nullptr, mesh};
    auto* box = mesh + 14;
    uint32_t seed = 1234567;
    const auto random = [&] {
        seed = seed * 1664525u + 1013904223u;
        return static_cast<int32_t>(seed) * 0x1.0p-22f;
    };
    bool ok = fast != original;
    for (unsigned i = 0; i < 2048 && ok; ++i) {
        for (auto& f : m) f = random();
        for (int j = 0; j < 6; ++j) box[j] = random();
        if (!(i % 7)) { m[0] = -0.f; m[1] = 0.f; box[0] = -0.f; box[3] = 0.f; }
        if (!(i % 13)) {
            const uint32_t special[]{1, 0x7f800000, 0x7fc00123, 0xff812345, 0x7f7fffff};
            std::memcpy(m + 4, special + (i % 5), 4);
        }
        for (unsigned k = 0; k < 5; ++k) {
            if (k == 2) box[4] = random();
            if (k == 3) m[11] = random();
            const unsigned flags = k == 4 ? 0x80 : 0x100;
            const unsigned mode = 0x1f80 | ((i % 4) << 13) | (i & 4 ? 0x8040 : 0);
            uint32_t expected[8]{123}, result[8]{123};
            _mm_setcsr(mode);
            void* p = original(instance, expected + 1, m, flags);
            const auto csr = _mm_getcsr();
            _mm_setcsr(mode);
            void* q = fast(instance, result + 1, m, flags);
            if (p != expected + 1 || q != result + 1 || csr != _mm_getcsr() ||
                std::memcmp(expected, result, sizeof(result))) {
                std::printf("Bounds mismatch %u/%u csr %x %x\n", i, k, csr, _mm_getcsr());
                ok = false;
                break;
            }
        }
    }
    _mm_setcsr(saved);
    for (unsigned moving : {0u, 1u}) {
        const auto measure = [&](Fn fn) {
            LARGE_INTEGER a{}, b{}, freq{};
            QueryPerformanceFrequency(&freq);
            float output[6]{};
            QueryPerformanceCounter(&a);
            for (unsigned j = 0; j < 100000; ++j) {
                m[10] = static_cast<float>(j * moving);
                fn(instance, output, m, 0);
            }
            QueryPerformanceCounter(&b);
            return (b.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart;
        };
        const auto baseline = measure(original);
        std::printf("Mesh bounds x100000 moving=%u retail %.3f ms, Rebirth %.3f ms\n", moving, baseline, measure(fast));
    }
    _mm_setcsr(saved);
    if (tkom::render::SetInstancePacking(module, false) != TKOM_OK || *slot != original) return false;
    if (ok) std::puts("Retail static mesh bounds: 10240 exact AABB, mutation, return and MXCSR checks");
    return ok;
}

static unsigned setupCalls;
static void __fastcall NullPass(void*,void*,void*,unsigned) {}
static void __fastcall NullProfile(void*,void*) {}
static unsigned __fastcall CountSetup(void*, void*, void*, unsigned, void*, void*) {
    return ++setupCalls;
}

static bool CheckRetailGroup(std::uintptr_t base) {
    auto* module = reinterpret_cast<void*>(base);
    auto** renderer = reinterpret_cast<void**>(base + 0x4F0A10);
    auto* saved = *renderer;
    void* deviceTable[105]{};
    deviceTable[82] = reinterpret_cast<void*>(&RecordDraw);
    deviceTable[94] = reinterpret_cast<void*>(&RecordConstants);
    deviceTable[102] = reinterpret_cast<void*>(&RecordFrequency);
    RenderDeviceProbe device{deviceTable, {}};
    void* fields[400]{};
    fields[20] = &device;
    void* vt[21]{};
    vt[16] = reinterpret_cast<void*>(&CountSetup);
    unsigned state[24]{}, model[22]{}, mesh[16]{4}, lights[34]{};
    void* pipeline[128]{};
    pipeline[124] = lights;
    void* self[18]{vt, state};
    uint32_t mat[16]{};
    mat[3] = reinterpret_cast<uint32_t>(self);
    mat[7] = 0x200000;
    void* group[4]{mesh,mat,nullptr,model};
    using Submit = void (__thiscall*)(void*,void*,void*,unsigned,void*);
    auto fn = reinterpret_cast<Submit>(base+0x1b7100);
    auto run = [&] {
        setupCalls = 0;
        device.calls.clear();
        vt[19] = *reinterpret_cast<void**>(base+0x39e3c0);
        vt[20] = *reinterpret_cast<void**>(base+0x39e3c4);
        void* builder[6]{pipeline,nullptr,nullptr,self};
        for (unsigned i=0; i<10; ++i) {
            group[2] = reinterpret_cast<void*>(1);
            model[0] = i;
            model[17] = i >= 3 ? 0x10000 : 0;
            mat[7] = i == 6 ? 0x280000 : 0x200000;
            if (i == 9) builder[1] = model;
            fn(builder,pipeline,group,i < 5 ? 2 : 1,nullptr);
        }
    };
    *renderer = fields;
    run();
    const auto expected = device.calls;
    bool ok = setupCalls == 10 && tkom::render::SetInstancePacking(module,true) == TKOM_OK;
    if (ok) {
        run();
        ok = setupCalls == 6 && device.calls == expected;
        std::printf("Retail group builder: 10 -> %u material setups, same device trace=%d\n",
            setupCalls, int(device.calls == expected));
        auto** table=reinterpret_cast<void**>(base+0x39e374);
        auto** ctx=reinterpret_cast<void**>(base+0x4ee7e4);
        auto** profile=reinterpret_cast<void**>(base+0x4f0bfc);
        void* context[16]{}, *profTable[23]{};
        void** profiler=profTable;
        profTable[22]=reinterpret_cast<void*>(&NullProfile);
        auto oldCtx=*ctx,oldProf=*profile;
        DWORD protect=0,tmp=0;
        if(!VirtualProtect(table+14,12,PAGE_READWRITE,&protect)) return false;
        void* backups[]{table[14],table[15],table[16]};
        *ctx=context; *profile=&profiler;
        table[14]=table[15]=reinterpret_cast<void*>(&NullPass);
        table[16]=reinterpret_cast<void*>(&CountSetup);
        self[0]=table;
        mesh[12]=reinterpret_cast<unsigned>(mat); mesh[14]=54;
        unsigned models[4][22]{};
        struct Record { void* mesh; unsigned* model; unsigned key; } records[4]{};
        for(unsigned j=0;j<4;++j){
            records[j]={mesh,models[j],0};
            models[j][0]=j+1;
            models[j][16]=j<2?j:2;
        }
        struct List { unsigned pad; Record* data; unsigned cap,size,ticket; } list{0,records,4,4,~0u};
        using Build=void(__thiscall*)(void*,unsigned,List*,unsigned);
        auto build=reinterpret_cast<Build>(base+0x1b5f70);
        auto submit=[&](unsigned pass){
            device.calls.clear();
            void* builder[6]{pipeline};
            build(builder,pass,&list,0);
            unsigned draws=0;
            for(size_t j=0;j<device.calls.size();){
                if(device.calls[j]==94) j+=3+4*device.calls[j+2];
                else if(device.calls[j]==102) j+=3;
                else if(device.calls[j]==82){++draws;j+=7;}
                else return ~0u;
            }
            return draws;
        };
        const auto merged=submit(2);
        unsigned enabled=0,executed=0,merges=0;
        ok=ok && tkom::render::ReadInstancePacking(module,enabled,executed,&merges)==TKOM_OK && merges;
        const auto depth=submit(1);
        models[1][17]=0x10000;
        const auto light=submit(2);
        models[1][17]=0;
        list.size=3;
        const auto shortRun=submit(2);
        list.size=4;
        ok = tkom::render::SetInstancePacking(module,false) == TKOM_OK && ok;
        const auto vanilla=submit(2);
        std::printf("Shadow native builder: retail=%u merged=%u depth=%u light=%u short=%u\n",
            vanilla,merged,depth,light,shortRun);
        ok=ok && vanilla==3 && merged==2 && depth==3 && light==3 && shortRun==3;
        *ctx=oldCtx; *profile=oldProf;
        std::memcpy(table+14,backups,sizeof(backups));
        VirtualProtect(table+14,12,protect,&tmp);
    }
    *renderer = saved;
    return ok;
}

static bool CheckRetailRendererPacking(std::uintptr_t base, unsigned slot_rva) {
    using Function = void (__thiscall*)(void*, const void*, unsigned, const void*, const void* const*, unsigned);
    auto* module = reinterpret_cast<void*>(base);
    const auto* slot = reinterpret_cast<Function volatile const*>(base + slot_rva);
    const auto original = *slot;
    const auto renderer = reinterpret_cast<void**>(base + 0x4F0A10);
    auto* original_renderer = *renderer;
    auto* staging = reinterpret_cast<uint32_t*>(base + 0x4EFC10);
    constexpr unsigned max_instances = 109;
    constexpr unsigned saved_constant_words = 54 * 16;
    std::array<uint32_t, saved_constant_words> initial_constants{};
    std::memcpy(initial_constants.data(), staging, sizeof(initial_constants));
    auto* start_register = reinterpret_cast<uint32_t*>(base + 0x49EC38);
    auto* register_count = reinterpret_cast<uint32_t*>(base + 0x4EEA0C);
    const uint32_t original_start = *start_register, original_count = *register_count;

    void* vtable[103]{};
    vtable[82] = reinterpret_cast<void*>(&RecordDraw);
    vtable[94] = reinterpret_cast<void*>(&RecordConstants);
    vtable[102] = reinterpret_cast<void*>(&RecordFrequency);
    RenderDeviceProbe probe{vtable, {}};
    probe.calls.reserve(max_instances * 20);
    void* renderer_fields[21]{};
    renderer_fields[20] = &probe;
    uint32_t material_fields[15]{}, mesh[9]{4, 0, 0, 0, 0, 3, 5, 6, 9};
    void* material[2]{nullptr, material_fields};
    std::array<std::array<uint32_t, 22>, max_instances> model{};
    std::array<const void*, max_instances> instances{};

    for (unsigned i = 0; i < max_instances; ++i) {
        for (unsigned word = 0; word < 16; ++word) model[i][word] = (i << 12) | (word << 2) | 0x7FC00001u;
        model[i][16] = i % 2 == 0 ? 6 : 0;
        model[i][21] = i % 3 == 0 ? 0x3E800000u : 0xBF800000u;
        instances[i] = model[i].data();
    }

    *renderer = renderer_fields;
    bool ok = true;
    for (const unsigned pass : {0u, 2u, 3u}) {
        for (const unsigned count : {0u, 1u, 2u, 53u, 54u, 55u, 108u, max_instances}) {
            if (!ok) break;
            probe.calls.clear();
            material_fields[14] = 0;
            if (count == 1) instances[0] = staging + 1; // overlapping input uses the exact retail instructions
            original(material, nullptr, pass, mesh, instances.data(), count);
            const auto expected = probe.calls;
            const uint32_t expected_material = material_fields[14];
            const uint32_t expected_start = *start_register, expected_count = *register_count;
            probe.calls.clear();
            material_fields[14] = 0;
            std::memcpy(staging, initial_constants.data(), sizeof(initial_constants));
            if (tkom::render::SetInstancePacking(module, true) != TKOM_OK) { ok = false; break; }
            (*slot)(material, nullptr, pass, mesh, instances.data(), count);
            ok = *slot != original && tkom::render::SetInstancePacking(module, false) == TKOM_OK && *slot == original &&
                probe.calls == expected && material_fields[14] == expected_material &&
                *start_register == expected_start && *register_count == expected_count;
            std::memcpy(staging, initial_constants.data(), sizeof(initial_constants));
            instances[0] = model[0].data();
        }
    }
    // Same geometry, adjacent groups split by model flags. Compare the
    // actual register payload in draw order, including the final dirty range.
    if (ok && slot_rva==0x39E3C4) {
        struct Trace {
            std::vector<uint32_t> constants, geometry;
            std::array<uint32_t, saved_constant_words> device{}, scratch{};
            std::vector<uint32_t> next;
            unsigned materialState=0;
            unsigned draws=0, start=0, dirty=0;
        };
        auto capture=[&](unsigned width,unsigned count,unsigned follow) {
            Trace t;
            probe.calls.clear();
            *register_count=original_count;
            *start_register=original_start;
            material_fields[14]=0;
            std::memcpy(staging,initial_constants.data(),sizeof(initial_constants));
            for(unsigned i=0;i<count;i+=width)
                original(material,nullptr,2,mesh,instances.data()+i,width);
            if(follow) {
                const auto offset=probe.calls.size();
                original(material,nullptr,2,mesh,instances.data()+54,follow);
                t.next.assign(probe.calls.begin()+offset,probe.calls.end());
            }
            const auto& c=probe.calls;
            for(size_t i=0;i<c.size();) {
                if(c[i]==94 && i+3<=c.size()) {
                    size_t end=i+3+4*c[i+2];
                    if(end>c.size()){ok=false;break;}
                    if(c[i+1]!=32 || end-i-3>t.device.size()){ok=false;break;}
                    std::copy(c.begin()+i+3,c.begin()+end,t.device.begin());
                    t.constants.insert(t.constants.end(),c.begin()+i+3,c.begin()+end);
                    i=end;
                } else if(c[i]==102) i+=3;
                else if(c[i]==82 && i+7<=c.size()){
                    std::vector<uint32_t> draw(c.begin()+i,c.begin()+i+7);
                    if(t.draws && t.geometry!=draw) ok=false;
                    t.geometry=draw;
                    ++t.draws;
                    i+=7;
                } else {ok=false;break;}
            }
            t.start=*start_register;
            t.dirty=*register_count;
            t.materialState=material_fields[14];
            std::memcpy(t.scratch.data(),staging,sizeof(initial_constants));
            return t;
        };
        const auto split=capture(1,54,0), batch=capture(54,54,0);
        const bool same=split.constants==batch.constants && split.geometry==batch.geometry;
        std::printf("Shadow draw test %u -> %u payload=%zu equal=%d final range=%u/%u -> %u/%u\n",
            split.draws,batch.draws,batch.constants.size(),int(same),split.start,split.dirty,batch.start,batch.dirty);
        ok=ok && split.draws==54 && batch.draws==1 && same && batch.constants.size()==864;
        // A later short draw can hide the dirty-count mismatch while leaving
        // stale GPU registers. Compare both the CPU staging area and the
        // entire simulated register bank after the next real retail call.
        for(unsigned n : {2u,4u,16u,54u}) {
            for(unsigned next : {1u,n-1,n,54u}) {
                const auto a=capture(1,n,next), b=capture(n,n,next);
                const bool equal=a.device==b.device && a.scratch==b.scratch &&
                    a.materialState==b.materialState && a.start==b.start && a.dirty==b.dirty;
                ok=ok && a.next==b.next && a.geometry==b.geometry &&
                    a.constants==b.constants && a.draws==n+1 && b.draws==2 &&
                    equal==(next>=n);
            }
        }
        if(ok) std::puts("Shadow successor: 16 retail comparisons, full overwrite required");
    }

    uint32_t enabled = 0, executed = 0;
    ok = ok && tkom::render::ReadInstancePacking(module, enabled, executed) == TKOM_OK && !enabled && executed;
    *renderer = original_renderer;
    *start_register = original_start;
    *register_count = original_count;
    std::memcpy(staging, initial_constants.data(), sizeof(initial_constants));
    if (ok) std::puts("Retail D3D9 instances: 24 exact constant buffers, draw sequences and stream frequencies checked, including overlap and restore");
    return ok;
}

static void InsertRetail(std::uintptr_t address, NativeSpatialTree* tree,
                         NativeSpatialNode* start, NativeSpatialNode* leaf) {
    __asm {
        mov ecx, tree
        mov edx, start
        push leaf
        mov eax, address
        call eax
        add esp, 4
    }
}

static NativeSpatialNode* CreateRetailLeaf(std::uintptr_t address, NativeSpatialTree* tree,
                                          const NativeSpatialNode* bounds, void* payload) {
    NativeSpatialNode* result;
    __asm {
        mov ecx, tree
        push payload
        push bounds
        mov eax, address
        call eax
        mov result, eax
    }
    return result;
}

static bool CheckRetailSpatialTransitions(const wchar_t* game_root) {
    using namespace tkom::spatial;
    TKOM_GameProfile* profile = nullptr;
    if (TKOM_OpenGameProfile(game_root, TKOM_GAME_PRODUCTION_1, &profile) != TKOM_OK)
        return false;
    TKOM_CloseGameProfile(profile);
    const auto path = std::wstring(game_root) + L"\\Enforce3_ltcg.dll";
    const auto engine = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!engine) return false;
    const auto base = reinterpret_cast<std::uintptr_t>(engine);
    const auto insert_address = base + 0x34B8C0;
    using Remove = NativeSpatialNode* (__fastcall*)(NativeSpatialTree*, NativeSpatialNode*);
    const auto remove = reinterpret_cast<Remove>(base + 0x34B740);

    constexpr std::size_t count = 24;
    NativeSpatialNode* leaves[count]{};
    unsigned payloads[count]{};
    using Free = void (__cdecl*)(void*);
    const auto release = *reinterpret_cast<Free const*>(base + 0x49ED4C);
    ReferenceTree::Index indices[count]{};
    ReferenceTree model;
    model.reserveLeaves(count);
    NativeSpatialTree native;
    const auto compare = [&](auto&& recurse, const NativeSpatialNode* node,
                             const NativeSpatialNode* parent, ReferenceTree::Index index) -> bool {
        if (!node || index == ReferenceTree::none)
            return !node && index == ReferenceTree::none;
        const auto& expected = model.node(index);
        if (node->parent != parent ||
            std::memcmp(node->min, expected.bounds.min, sizeof(expected.bounds.min)) ||
            std::memcmp(node->max, expected.bounds.max, sizeof(expected.bounds.max)))
            return false;
        if (!node->child[1]) {
            for (std::size_t i = 0; i < count; ++i)
                if (node == leaves[i])
                    return index == indices[i] && expected.child[1] == ReferenceTree::none;
            return false;
        }
        return recurse(recurse, node->child[0], node, expected.child[0]) &&
               recurse(recurse, node->child[1], node, expected.child[1]);
    };

    bool ok = true;
    for (std::size_t i = 0; i < count && ok; ++i) {
        const float x = static_cast<float>((i * 13) % count) + 1;
        const float y = static_cast<float>((i * 17) % count) + 1;
        const Bounds bounds{{x, y, 1}, {x + 2, y + 3, 5}};
        NativeSpatialNode source{};
        std::memcpy(source.min, bounds.min, sizeof(bounds.min));
        std::memcpy(source.max, bounds.max, sizeof(bounds.max));
        auto model_start = model.root();
        if (i > 2 && i % 3 != 0) {
            auto* start = native.root;
            for (unsigned j = 0; j < i % 3 && start->child[1]; ++j) {
                const auto branch = (i >> j) & 1;
                start = start->child[branch];
                model_start = model.node(model_start).child[branch];
            }
            // Allocate an engine-owned leaf using an isolated empty tree.
            NativeSpatialTree isolated;
            leaves[i] = CreateRetailLeaf(base + 0x34BF00, &isolated, &source, &payloads[i]);
            InsertRetail(insert_address, &native, start, leaves[i]);
        } else {
            leaves[i] = CreateRetailLeaf(base + 0x34BF00, &native, &source, &payloads[i]);
        }

        indices[i] = model.insert(bounds, model_start);
        ok = reinterpret_cast<std::uintptr_t>(leaves[i]) % 16 == 0 &&
             reinterpret_cast<void*>(leaves[i]->child[0]) == &payloads[i] &&
             !native.cache && compare(compare, native.root, nullptr, model.root());
    }
    for (std::size_t i = 0; i < count && ok; ++i) {
        auto* anchor = remove(&native, leaves[i]);
        const int lookahead = static_cast<int>(i % 5) - 1;
        if (lookahead < 0)
            anchor = native.root;
        else
            for (int step = 0; step < lookahead && anchor && anchor->parent; ++step)
                anchor = anchor->parent;
        const float x = static_cast<float>(i + 50);
        const Bounds bounds{{x, x, 1}, {x + 2, x + 3, 5}};
        std::memcpy(leaves[i]->min, bounds.min, sizeof(bounds.min));
        std::memcpy(leaves[i]->max, bounds.max, sizeof(bounds.max));
        if (!native.cache) {
            ok = false;
            break;
        }
        InsertRetail(insert_address, &native, anchor, leaves[i]);
        model.update(indices[i], bounds, lookahead);
        ok = !native.cache && compare(compare, native.root, nullptr, model.root());
    }
    for (std::size_t i = 0; i < count && leaves[i]; ++i) {
        remove(&native, leaves[i]);
        release(leaves[i]);
        model.erase(indices[i]);
        ok = compare(compare, native.root, nullptr, model.root()) && ok;
    }
    if (native.cache) release(native.cache);

    ok = CheckRetailParallelMaintenance(base) && ok;
    ok = CheckRetailVisibility(base) && ok;
    ok = CheckRetailBounds(base) && ok;
    ok = CheckRetailRendererPacking(base, 0x39E3C4) && ok;
    ok = CheckRetailRendererPacking(base, 0x39E194) && ok;
    ok = CheckRetailGroup(base) && ok;
    FreeLibrary(engine);
    return ok;
}
#endif

static bool CheckVmConversions() {
    // Includes rounding boundaries, infinities, signaling/quiet NaNs and
    // out-of-range values. Expected results come from the retail SSE opcodes.
    const uint32_t samples[] = {0, 1, 0xFFFFFFFF, 0x80000000, 0x7FFFFFFF,
        0x01000001, 0x7F800000, 0xFF800000, 0x7FC00001, 0x7F800001,
        0x4F000000, 0xCF000000, 0x3FFFFFFF, 0xBFFFFFFF};
    const uint32_t original_mxcsr = _mm_getcsr();
    bool ok = true;
    for (unsigned rounding = 0; rounding < 4; ++rounding) {
        for (const uint32_t bits : samples) {
            for (const uint32_t opcode : {37u, 38u}) {
                const uint32_t initial_mxcsr = 0x1F80 | (rounding << 13);
                uint32_t expected = 0;
                _mm_setcsr(initial_mxcsr);
                if (opcode == 37) {
                    __asm {
                        movd xmm0, bits
                        cvtdq2ps xmm0, xmm0
                        movd expected, xmm0
                    }
                } else {
                    __asm {
                        movd xmm0, bits
                        cvttss2si eax, xmm0
                        mov expected, eax
                    }
                }
                const uint32_t expected_mxcsr = _mm_getcsr();
                _mm_setcsr(initial_mxcsr);
                uint32_t memory[2] = {bits, 0};
                const uint32_t code[] = {0xC00 | opcode, 0x4000, 0x4004, 0x4FF};
                tkom::vm::State state;
                bool fallback = false;
                const auto result = tkom::vm::RunCapturedBlock(
                    reinterpret_cast<const uint8_t*>(code), sizeof(code),
                    {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)}, 1, state, fallback);
                const uint32_t actual_mxcsr = _mm_getcsr();
                ok = ok && result == TKOM_OK && !fallback && memory[1] == expected &&
                    actual_mxcsr == expected_mxcsr && state.instruction_offset == 12;
            }
        }
    }
    _mm_setcsr(original_mxcsr);
    return ok;
}

static bool CheckVmArithmetic() {
    const uint32_t values[] = {0, 1, 31, 32, 33, 255, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF};
    for (const uint32_t left : values) {
        for (const uint32_t right : values) {
            for (const uint32_t opcode : {54u, 58u, 59u, 61u, 62u, 63u, 66u}) {
                uint32_t expected = 0;
                switch (opcode) {
                case 54:
                    __asm { mov eax, left }
                    __asm { add eax, right }
                    __asm { mov expected, eax }
                    break;
                case 63:
                    __asm { mov eax, left }
                    __asm { sub eax, right }
                    __asm { mov expected, eax }
                    break;
                case 66:
                    __asm { mov eax, left }
                    __asm { imul eax, right }
                    __asm { mov expected, eax }
                    break;
                case 58:
                    __asm { mov eax, left }
                    __asm { and eax, right }
                    __asm { mov expected, eax }
                    break;
                case 59:
                    __asm { mov eax, left }
                    __asm { or eax, right }
                    __asm { mov expected, eax }
                    break;
                case 61:
                    __asm { mov eax, left }
                    __asm { mov ecx, right }
                    __asm { shl eax, cl }
                    __asm { mov expected, eax }
                    break;
                case 62:
                    __asm { mov eax, left }
                    __asm { mov ecx, right }
                    __asm { sar eax, cl }
                    __asm { mov expected, eax }
                    break;
                }
                // Validate an independent output and aliasing either input.
                for (uint32_t output : {0x4000u, 0x4004u, 0x4008u}) {
                    uint32_t memory[3] = {left, right, 0xBAD};
                    const uint32_t code[] = {0x1000 | opcode, 0x4000, 0x4004, output, 0x4FF};
                    tkom::vm::State state;
                    state.comparison_flags = 0x41;
                    bool fallback = false;
                    const auto result = tkom::vm::RunCapturedBlock(
                        reinterpret_cast<const uint8_t*>(code), sizeof(code),
                        {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)}, 1, state, fallback);
                    const uint8_t flags = opcode == 58 || opcode == 59 ?
                        (expected == 0 ? 0x40 : static_cast<uint8_t>(expected >> 31)) : 0x41;
                    if (result != TKOM_OK || fallback || state.instruction_offset != 16 ||
                        state.instructions_executed != 1 || memory[(output - 0x4000) / 4] != expected ||
                        state.comparison_flags != flags)
                        return false;
                }
            }
        }
    }
    const uint32_t code[] = {
        0x1036, 0x4000, 0x4004, 0x4008,
        0xC29, 0x400C, 0x4008,
        0x0002040D, 0x4FF, 0x4FF
    };
    uint32_t memory[4] = {7, 9, 0, 16};
    tkom::vm::State state;
    bool fallback = false;
    return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
        {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)}, 10, state, fallback) == TKOM_OK &&
        fallback && state.instruction_offset == 36 && state.instructions_executed == 3 &&
        state.comparison_flags == 0x40 && memory[2] == 16;
}

static bool CheckVmFloatArithmetic() {
    const uint32_t samples[] = {0, 0x80000000, 0x3F800000, 0xBF800000,
        0x7F800000, 0xFF800000, 0x7FC01234, 0x7F801234, 1, 0x7F7FFFFF};
    const uint32_t original = _mm_getcsr();
    bool ok = true;
    for (uint32_t opcode : {55u, 64u, 67u}) {
        for (uint32_t left : samples) {
            for (uint32_t right : samples) {
                uint32_t expected = 0;
                _mm_setcsr(0x1F80);
                if (opcode == 55) {
                    __asm { movd xmm0, right }
                    __asm { movd xmm1, left }
                    __asm { addss xmm0, xmm1 }
                } else if (opcode == 64) {
                    __asm { movd xmm0, left }
                    __asm { movd xmm1, right }
                    __asm { subss xmm0, xmm1 }
                } else {
                    __asm { movd xmm0, right }
                    __asm { movd xmm1, left }
                    __asm { mulss xmm0, xmm1 }
                }
                __asm { movd expected, xmm0 }
                const uint32_t flags = _mm_getcsr();
                _mm_setcsr(0x1F80);
                const uint32_t code[] = {0x1000 | opcode, 0x4000, 0x4004, 0x4008, 0x4FF};
                uint32_t memory[] = {left, right, 0};
                tkom::vm::State state;
                bool fallback = false;
                const auto result = tkom::vm::RunCapturedBlock(
                    reinterpret_cast<const uint8_t*>(code), sizeof(code),
                    {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)}, 1, state, fallback);
                const uint32_t actual_flags = _mm_getcsr();
                ok = ok && result == TKOM_OK && !fallback && memory[2] == expected &&
                    flags == actual_flags && state.instruction_offset == 16;
            }
        }
    }
    _mm_setcsr(original);
    return ok;
}

static bool CheckVmStack() {
    // Capture a descriptor whose flag 0x04 redirects its data through word 0.
    uint32_t memory[16]{};
    memory[0] = 0x4020;
    auto* bytes = reinterpret_cast<uint8_t*>(memory);
    bytes[10] = 3;
    bytes[14] = 4;
    memory[8] = 0x12345678;
    memory[9] = 0x87654321;
    const uint32_t code[] = {0x00020815, 0x4000, 0x00020819, 0x4000, 0x4FF};
    uint32_t stack[8]{};
    tkom::vm::State state;
    state.stack = stack;
    state.stack_capacity = 8;
    bool fallback = false;
    const auto run = [&](uint32_t budget) {
        return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
            {0x4000, bytes, sizeof(memory)}, budget, state, fallback);
    };
    if (run(1) != TKOM_OK || fallback || state.stack_depth != 3 ||
        stack[0] != 0x30002 || stack[1] != memory[8] || stack[2] != memory[9] ||
        state.instruction_offset != 8)
        return false;
    memory[8] = memory[9] = 0;
    if (run(1) != TKOM_OK || fallback || state.stack_depth != 0 ||
        memory[8] != 0x12345678 || memory[9] != 0x87654321 ||
        state.instruction_offset != 16)
        return false;
    // Underflow must preserve the state and memory of the failing instruction.
    state.instruction_offset = 8;
    if (run(1) != TKOM_ERROR_INVALID_ARGUMENT || state.stack_depth != 0 ||
        state.instruction_offset != 8 || memory[8] != 0x12345678)
        return false;
    state.instruction_offset = 0;
    state.stack_capacity = 2;
    if (run(1) != TKOM_ERROR_INVALID_ARGUMENT || state.stack_depth != 0 ||
        state.instruction_offset != 0)
        return false;
    state.stack_capacity = 8;
    memory[0] = 0xFFFFFFFE;
    return run(1) == TKOM_OK && fallback && state.stack_depth == 0 &&
        state.instruction_offset == 0;
}

static bool CheckVmInstanceVariables() {
    uint32_t memory[64]{};
    // Table[0] = { instance slot, descriptor }. Instance stores data-base
    // displacement at +8. Descriptor stores signed word offset at +12.
    memory[0] = 0x4020;
    memory[1] = 0x4030;
    memory[8] = 0x4040;
    memory[15] = 0xFFFF; // word offset -1
    memory[18] = 20;
    memory[20] = 12; // instance +20 -4
    memory[30] = 30;
    const uint32_t code[] = {0x813, 0, 0x1036, 0, 0x4078, 0, 0x4FF};
    tkom::vm::MemoryWindow window{0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory), 0x4000};
    tkom::vm::State state;
    bool fallback = false;
    if (tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
            window, 10, state, fallback) != TKOM_OK || !fallback ||
        memory[20] != 43 || state.instructions_executed != 2 || state.instruction_offset != 24)
        return false;
    // Null instance yields an untouched instruction for native error handling.
    memory[8] = 0;
    state = {};
    return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
        window, 10, state, fallback) == TKOM_OK && fallback &&
        state.instruction_offset == 0 && state.instructions_executed == 0 && memory[20] == 43;
}

static bool CheckNativeScalarReturns(HMODULE engine) {
    using namespace tkom::vm;
    using Pop = NativeFrame* (__thiscall*)(void*, NativeThread*);
    const auto pop = reinterpret_cast<Pop>(reinterpret_cast<uintptr_t>(engine) + 0x10AEC0);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    for (uint32_t a : {0u, 1u, 7u, 15u}) {
        for (uint32_t b : {0u, 1u, 7u, 15u}) {
            for (uint32_t c : {0u, 1u, 7u, 15u}) {
                NativeThread native{}, model{};
                uint8_t original_tables[3][15 * 24]{};
                uint8_t modeled_tables[3][15 * 24]{};
                uint32_t context[0x200 / 4]{};
                uint32_t instance = 0xABCD, modeled_instance = instance;
                context[0x128 / 4] = address(&instance);
                context[0x114 / 4] = address(original_tables[0]);
                context[0x124 / 4] = address(original_tables[1]);
                context[0x120 / 4] = address(original_tables[2]);
                native.stack_depth = 2;
                native.frames[1].instance = 0x1234;
                native.frames[2].zeroed_on_push = a | (b << 4) | (c << 8);
                native.frames[2].copied_from_thread_0x2C = 3;
                native.opaque_2C = 3 + (a + b + c) * 2;
                for (uint32_t index = 0; index < (a + b + c) * 2; ++index) {
                    const uint32_t word = index * 0x12345u + 0xAB;
                    std::memcpy(reinterpret_cast<uint8_t*>(&native) + 0x30 + (3 + index) * 4,
                        &word, sizeof(word));
                }
                model = native;
                ValueRestoreTables targets{};
                for (unsigned group = 0; group < 3; ++group)
                    targets.groups[group] = {modeled_tables[group], 15};
                const auto* original = pop(context, &native);
                NativeFrame* restored = nullptr;
                if (!PopValueFrame(model, targets, modeled_instance, restored) ||
                    instance != modeled_instance || std::memcmp(&native, &model, sizeof(native)) ||
                    std::memcmp(original_tables, modeled_tables, sizeof(original_tables)) ||
                    reinterpret_cast<const uint8_t*>(original) - reinterpret_cast<const uint8_t*>(&native) !=
                    reinterpret_cast<const uint8_t*>(restored) - reinterpret_cast<const uint8_t*>(&model))
                    return false;
            }
        }
    }
    return true;
}

static bool CheckNativeVectorReturns(HMODULE engine) {
    using namespace tkom::vm;
    using Pop = NativeFrame* (__thiscall*)(void*, NativeThread*);
    const auto pop = reinterpret_cast<Pop>(reinterpret_cast<uintptr_t>(engine) + 0x10AEC0);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    for (uint32_t count = 0; count <= 15; ++count) {
        NativeThread native{}, model{};
        uint32_t original_vectors[15][3]{}, modeled_vectors[15][3]{};
        uint32_t descriptors[15][6]{};
        uint32_t* targets[15]{};
        uint8_t original_scalars[3][24]{}, modeled_scalars[3][24]{};
        uint32_t context[0x200 / 4]{};
        uint32_t instance = 0xABCD, modeled_instance = instance;
        context[0x128 / 4] = address(&instance);
        context[0x118 / 4] = address(descriptors);
        context[0x114 / 4] = address(original_scalars[0]);
        context[0x124 / 4] = address(original_scalars[1]);
        context[0x120 / 4] = address(original_scalars[2]);
        for (unsigned index = 0; index < 15; ++index) {
            descriptors[index][0] = address(original_vectors[index]);
            targets[index] = modeled_vectors[index];
        }
        native.stack_depth = 2;
        native.frames[1].instance = 0x1234;
        native.frames[2].zeroed_on_push = 0x111 | (count << 16);
        native.frames[2].copied_from_thread_0x2C = 3;
        native.opaque_2C = 3 + 6 + count * 4;
        for (uint32_t index = 0; index < 6 + count * 4; ++index) {
            const uint32_t word = index * 0x12345u + 0x7F800001;
            std::memcpy(reinterpret_cast<uint8_t*>(&native) + 0x30 + (3 + index) * 4,
                &word, sizeof(word));
        }
        model = native;
        ValueRestoreTables tables{};
        for (unsigned group = 0; group < 3; ++group)
            tables.groups[group] = {modeled_scalars[group], 1};
        tables.vectors = targets;
        tables.vector_count = 15;
        const auto* original = pop(context, &native);
        NativeFrame* restored = nullptr;
        if (!PopValueFrame(model, tables, modeled_instance, restored) ||
            modeled_instance != instance || std::memcmp(&model, &native, sizeof(native)) ||
            std::memcmp(modeled_vectors, original_vectors, sizeof(original_vectors)) ||
            std::memcmp(modeled_scalars, original_scalars, sizeof(original_scalars)) ||
            reinterpret_cast<const uint8_t*>(original) - reinterpret_cast<const uint8_t*>(&native) !=
            reinterpret_cast<const uint8_t*>(restored) - reinterpret_cast<const uint8_t*>(&model))
            return false;
    }
    return true;
}

static bool CheckNativeFrames(HMODULE engine) {
    using namespace tkom::vm;
    using Push = NativeFrame* (__thiscall*)(NativeThread*, const void*, uint32_t);
    using Pop = NativeFrame* (__thiscall*)(void*, NativeThread*);
    const uintptr_t base = reinterpret_cast<uintptr_t>(engine);
    const auto push = reinterpret_cast<Push>(base + 0x109990);
    const auto pop = reinterpret_cast<Pop>(base + 0x10AEC0);
    NativeThread native{}, model{};
    std::memset(&native, 0xCD, sizeof(native));
    native.stack_depth = 0;
    native.opaque_2C = 11;
    model = native;
    uint32_t function[12]{};
    function[2] = 0x12345000;
    uint32_t instance = 0xABCDEF;
    uint32_t context[0x200 / 4]{};
    context[0x128 / 4] = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(&instance));
    for (unsigned depth = 1; depth <= 127; ++depth) {
        const auto* original = push(&native, function, depth);
        auto* replacement = PushFrame(model, static_cast<uint32_t>(reinterpret_cast<uintptr_t>(function)),
            function[2], depth);
        if (!original || !replacement ||
            reinterpret_cast<const uint8_t*>(original) - reinterpret_cast<const uint8_t*>(&native) !=
            reinterpret_cast<const uint8_t*>(replacement) - reinterpret_cast<const uint8_t*>(&model) ||
            std::memcmp(&native, &model, sizeof(native)))
            return false;
        native.opaque_2C = model.opaque_2C = depth * 2;
    }
    if (push(&native, function, 1) || PushFrame(model, 1, 2, 3) ||
        std::memcmp(&native, &model, sizeof(native)))
        return false;
    for (unsigned depth = 127; depth > 0; --depth) {
        const auto* original = pop(context, &native);
        NativeFrame* replacement = nullptr;
        uint32_t modeled_instance = instance;
        if (!PopPlainFrame(model, modeled_instance, replacement) ||
            instance != modeled_instance || std::memcmp(&native, &model, sizeof(native)) ||
            reinterpret_cast<const uint8_t*>(original) - reinterpret_cast<const uint8_t*>(&native) !=
            reinterpret_cast<const uint8_t*>(replacement) - reinterpret_cast<const uint8_t*>(&model))
            return false;
    }
    return true;
}

static bool CheckNativeStaticCall(HMODULE engine, bool member = false) {
    using namespace tkom::vm;
    using Run = void (__thiscall*)(void*, NativeThread*, NativeFrame*, int);
    const auto run = reinterpret_cast<Run>(reinterpret_cast<uintptr_t>(engine) + 0x10BA60);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    struct Arena {
        uint32_t module[0x90 / 4]{};
        uint32_t functions[2]{};
        uint32_t methods[2]{};
        uint32_t type[0x6C / 4]{};
        uint32_t instance[3]{};
        uint32_t instance_slot = 0;
        uint32_t call[3]{};
        uint32_t caller[12]{};
        uint32_t callee[12]{};
        uint32_t value = 5;
        uint32_t code[9]{};
    } arena;
    arena.module[0x20 / 4] = address(arena.functions);
    arena.module[0x88 / 4] = address(arena.call);
    arena.functions[0] = address(arena.caller);
    arena.functions[1] = address(arena.callee);
    arena.call[0] = address(arena.module);
    arena.call[1] = 2;
    if (member) {
        arena.methods[0] = address(arena.caller);
        arena.methods[1] = address(arena.callee);
        // Deliberately different module slot verifies class dispatch.
        arena.functions[1] = address(arena.caller);
        arena.type[0x60 / 4] = address(arena.methods);
        arena.type[0x68 / 4] = 2;
        arena.instance[1] = address(arena.type);
        arena.instance_slot = address(arena.instance);
        arena.call[2] = address(&arena.instance_slot);
    }
    arena.caller[2] = address(arena.code);
    arena.callee[2] = address(arena.code + 6);
    arena.caller[0x20 / 4] = arena.callee[0x20 / 4] = address(arena.module);
    const uint32_t program[] = {0x806, 0, 0x813, address(&arena.value),
        0x401, 0, 0x813, address(&arena.value), 0x408};
    std::memcpy(arena.code, program, sizeof(program));
    NativeThread native{}, modeled{};
    native.stack_depth = 1;
    native.status = 5;
    native.frames[1].instruction_or_code_word = address(arena.code);
    native.frames[1].function = address(arena.caller);
    modeled = native;
    uint32_t context[0x200 / 4]{}, instance = 0;
    context[0x128 / 4] = address(&instance);
    context[0x184 / 4] = address(&native);
    run(context, &native, &native.frames[1], 0);
    if (arena.value != 7 || native.stack_depth != 1 ||
        context[0xA8 / 4] != 5 || context[0xAC / 4] != 1)
        return false;
    arena.value = 5;
    State state;
    state.thread = &modeled;
    state.bytecode_address = address(arena.code);
    bool fallback = false;
    if (RunCapturedBlock(reinterpret_cast<const uint8_t*>(arena.code), sizeof(arena.code),
            {address(&arena), reinterpret_cast<uint8_t*>(&arena), sizeof(arena)},
            100, state, fallback) != TKOM_OK || !fallback || arena.value != 7 ||
        state.instruction_offset != 16 || state.instructions_executed != 4 ||
        state.calls_executed != 1 || state.parameter_address != address(arena.code) + 8 ||
        modeled.stack_depth != native.stack_depth ||
        std::memcmp(&modeled.frames[2], &native.frames[2], sizeof(NativeFrame)) ||
        modeled.frames[1].instance != native.frames[1].instance ||
        modeled.frames[1].function != native.frames[1].function ||
        modeled.frames[1].instruction_or_code_word + 4 != native.frames[1].instruction_or_code_word)
        return false;
    if (member) {
        const auto refuse = [&] {
            state.instruction_offset = 0;
            state.calls_executed = 0;
            const auto previous = modeled;
            const auto result = RunCapturedBlock(reinterpret_cast<const uint8_t*>(arena.code),
                sizeof(arena.code), {address(&arena), reinterpret_cast<uint8_t*>(&arena), sizeof(arena)},
                100, state, fallback);
            return result == TKOM_OK && fallback && state.instruction_offset == 0 &&
                state.instructions_executed == 0 && state.calls_executed == 0 &&
                modeled.stack_depth == previous.stack_depth &&
                std::memcmp(&modeled.frames[2], &previous.frames[2], sizeof(NativeFrame)) == 0;
        };
        arena.instance_slot = 0;
        if (!refuse()) return false;
        arena.instance_slot = address(arena.instance);
        arena.type[0x68 / 4] = 1;
        if (!refuse()) return false;
        arena.type[0x68 / 4] = 2;
    }
    // Refuse parameterized calls before pushing a frame.
    arena.callee[0x1C / 4] = 1;
    modeled.stack_depth = 1;
    state.instruction_offset = 0;
    state.calls_executed = 0;
    return RunCapturedBlock(reinterpret_cast<const uint8_t*>(arena.code), sizeof(arena.code),
        {address(&arena), reinterpret_cast<uint8_t*>(&arena), sizeof(arena)},
        100, state, fallback) == TKOM_OK && fallback &&
        state.instruction_offset == 0 && state.instructions_executed == 0 &&
        state.calls_executed == 0 && modeled.stack_depth == 1;
}

static bool CheckNativeAddBatch(HMODULE engine) {
    using Run = void (__thiscall*)(void*, void*, void*, int);
    const auto run = reinterpret_cast<Run>(reinterpret_cast<uintptr_t>(engine) + 0x10BA60);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    for (unsigned count : {1u, 2u, 31u, 32u, 33u, 65u}) {
        uint32_t values[3] = {0x7FFFFFFF, 3, 0x7FFFFFFFu + count * 3u};
        uint32_t code[65 * 4 + 8]{};
        for (unsigned i = 0; i < count; ++i) {
            code[i * 4] = 0x1036;
            code[i * 4 + 1] = address(values);
            code[i * 4 + 2] = address(values + 1);
            code[i * 4 + 3] = address(values);
        }
        code[count * 4] = 0xC29;
        code[count * 4 + 1] = address(values + 2);
        code[count * 4 + 2] = address(values);
        code[count * 4 + 3] = 0x0003040D;
        code[count * 4 + 4] = 0x813;
        code[count * 4 + 5] = address(values);
        code[count * 4 + 6] = 0x401;
        uint32_t context[0x200 / 4]{}, thread[0x1C30 / 4]{};
        uint32_t function[12]{}, module[0x90 / 4]{}, instance = 0;
        uint32_t frame[6] = {address(code), address(function), 0, 0, 0, 0};
        function[0x20 / 4] = address(module);
        context[0x128 / 4] = address(&instance);
        context[0x184 / 4] = address(thread);
        thread[0x20 / 4] = 5;
        run(context, thread, frame, 0);
        const uint32_t expected_value = values[0];
        const uint32_t expected_ip = frame[0];
        const uint32_t expected_count = context[0xA8 / 4];
        values[0] = 0x7FFFFFFF;
        frame[0] = address(code);
        context[0xA8 / 4] = 0;
        context[0x180 / 4] = 0;
        if (!tkom::vm::SetAddBatch(engine, true))
            return false;
        run(context, thread, frame, 0);
        if (!tkom::vm::SetAddBatch(engine, false))
            return false;
        if (values[0] != expected_value || frame[0] != expected_ip ||
            context[0xA8 / 4] != expected_count)
            return false;
        if (count == 65) {
            LARGE_INTEGER frequency{}, start{}, finish{};
            QueryPerformanceFrequency(&frequency);
            double milliseconds[2]{};
            for (unsigned mode = 0; mode < 2; ++mode) {
                if (mode && !tkom::vm::SetAddBatch(engine, true)) return false;
                QueryPerformanceCounter(&start);
                for (unsigned repeat = 0; repeat < 4000; ++repeat) {
                    values[0] = 0x7FFFFFFF;
                    frame[0] = address(code);
                    context[0xA8 / 4] = 0;
                    context[0x180 / 4] = 0;
                    run(context, thread, frame, 0);
                }
                QueryPerformanceCounter(&finish);
                if (mode && !tkom::vm::SetAddBatch(engine, false)) return false;
                milliseconds[mode] = 1000.0 * static_cast<double>(finish.QuadPart - start.QuadPart) /
                    static_cast<double>(frequency.QuadPart);
                if (values[0] != expected_value || frame[0] != expected_ip ||
                    context[0xA8 / 4] != expected_count) return false;
            }
            std::printf("Retail VM 4000 x 65 additions: original %.3f ms, batched %.3f ms\n",
                milliseconds[0], milliseconds[1]);
        }
    }
    return tkom::vm::AddBatchExtraInstructions() > 0;
}

static bool CheckNativeMixedBatch(HMODULE engine, uint32_t head) {
    using Run = void (__thiscall*)(void*, void*, void*, int);
    const auto run = reinterpret_cast<Run>(reinterpret_cast<uintptr_t>(engine) + 0x10BA60);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    for (uint32_t left : {0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
        for (uint32_t right : {0u, 1u, 31u, 32u, 33u}) {
            for (uint32_t opcode : {30u, 55u, 58u, 59u, 60u, 61u, 62u, 63u, 64u, 66u, 67u}) {
                for (unsigned alias = 0; alias < 3; ++alias) {
                    for (uint32_t branch : {13u, 14u}) {
                        uint32_t values[4] = {left, right, 0, 0};
                        uint32_t code[] = {
                            0xC29, address(values), address(values + 1),
                            0x1000 | head, address(values), address(values + 1), address(values + 2),
                            0x1000 | opcode, address(values), address(values + 1), address(values + alias),
                            0x00030400 | branch, 0x813, address(values + 3), 0x401, 0
                        };
                        if (opcode == 30) {
                            code[7] = 0xC1E;
                            code[9] = address(values + alias);
                            std::memmove(code + 10, code + 11, sizeof(uint32_t) * 5);
                        }
                        if (head == 30) {
                            code[3] = 0xC1E;
                            code[5] = address(values + 2);
                            std::memmove(code + 6, code + 7, sizeof(uint32_t) * 9);
                        }
                        uint32_t context[0x200 / 4]{}, thread[0x1C30 / 4]{};
                        uint32_t function[12]{}, module[0x90 / 4]{}, instance = 0;
                        uint32_t frame[6] = {address(code), address(function), 0, 0, 0, 0};
                        function[0x20 / 4] = address(module);
                        context[0x128 / 4] = address(&instance);
                        context[0x184 / 4] = address(thread);
                        thread[0x20 / 4] = 5;
                        const unsigned saved = _mm_getcsr();
                        const unsigned mode = 0x1f80 | ((right % 4) << 13);
                        _mm_setcsr(mode);
                        run(context, thread, frame, 0);
                        const unsigned expected_csr = _mm_getcsr();
                        uint32_t expected[4];
                        std::memcpy(expected, values, sizeof(expected));
                        const uint32_t expected_ip = frame[0];
                        const uint32_t expected_count = context[0xA8 / 4];
                        values[0] = left; values[1] = right;
                        values[2] = values[3] = 0;
                        frame[0] = address(code);
                        context[0xA8 / 4] = 0;
                        context[0x180 / 4] = 0;
                        if (!tkom::vm::SetAddBatch(engine, true)) return false;
                        const uint32_t fused_before = tkom::vm::AddBatchExtraInstructions();
                        _mm_setcsr(mode);
                        run(context, thread, frame, 0);
                        const unsigned actual_csr = _mm_getcsr();
                        _mm_setcsr(saved);
                        if (!tkom::vm::SetAddBatch(engine, false)) return false;
                        if (actual_csr != expected_csr || std::memcmp(expected, values, sizeof(expected)) ||
                            frame[0] != expected_ip || context[0xA8 / 4] != expected_count ||
                            tkom::vm::AddBatchExtraInstructions() - fused_before != 1)
                            return false;
                    }
                }
            }
        }
    }
    return true;
}

static bool CheckNativeCompareBranches(HMODULE engine) {
    using Run = void (__thiscall*)(void*, void*, void*, int);
    const auto run = reinterpret_cast<Run>(reinterpret_cast<uintptr_t>(engine) + 0x10BA60);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    for (uint32_t branch : {2u, 9u, 10u, 11u, 12u, 13u, 14u}) {
        for (uint32_t left : {0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
            for (uint32_t right : {0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu}) {
                uint32_t values[] = {left, right, 0};
                uint32_t code[] = {0xC29, address(values), address(values + 1),
                    0x00030400 | branch, 0x813, address(values + 2), 0x401, 0};
                uint32_t context[0x200 / 4]{}, thread[0x1C30 / 4]{};
                uint32_t function[12]{}, module[0x90 / 4]{}, instance = 0;
                uint32_t frame[6] = {address(code), address(function), 0, 0, 0, 0};
                function[0x20 / 4] = address(module);
                context[0x128 / 4] = address(&instance);
                context[0x184 / 4] = address(thread);
                thread[0x20 / 4] = 5;
                run(context, thread, frame, 0);
                const uint32_t expected_value = values[2];
                const uint32_t expected_ip = frame[0];
                const uint32_t expected_count = context[0xA8 / 4];
                values[2] = 0;
                frame[0] = address(code);
                context[0xA8 / 4] = 0;
                context[0x180 / 4] = 0;
                if (!tkom::vm::SetAddBatch(engine, true)) return false;
                run(context, thread, frame, 0);
                if (!tkom::vm::SetAddBatch(engine, false)) return false;
                if (values[2] != expected_value || frame[0] != expected_ip ||
                    context[0xA8 / 4] != expected_count) return false;
            }
        }
    }
    std::puts("Retail comparison/branch fusion: 175 wraparound and conditional comparisons passed");
    return true;
}

static bool CheckNativeScalarArrayReads(HMODULE engine) {
    using Run = void (__thiscall*)(void*, void*, void*, int);
    const auto run = reinterpret_cast<Run>(reinterpret_cast<uintptr_t>(engine) + 0x10BA60);
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    for (uint32_t columns : {0u, 1u, 7u}) {
        uint32_t values[56]{};
        for (size_t i = 0; i < std::size(values); ++i) values[i] = static_cast<uint32_t>(i) ^ 0x81AC4320u;
        const uint32_t count = 8 * (columns ? columns : 1);
        for (uint32_t index = 0; index < count; ++index) {
            uint32_t array[5]{address(values), 0, 0, 0, (columns << 16) | 8u};
            uint32_t destination[5]{0, 0, 0, 0, 1}, copied = 0;
            uint32_t code[]{0x1033, address(array), address(destination), address(&index),
                0xC1E, address(destination), address(&copied), 0x401, 0};
            uint32_t context[0x200 / 4]{}, thread[0x1C30 / 4]{};
            uint32_t function[12]{}, module[0x90 / 4]{}, instance = 0;
            uint32_t frame[6]{address(code), address(function)};
            function[0x20 / 4] = address(module);
            context[0x128 / 4] = address(&instance);
            context[0x184 / 4] = address(thread);
            thread[0x20 / 4] = 5;
            run(context, thread, frame, 0);
            const uint32_t expected_ip = frame[0], expected_steps = context[0xA8 / 4];
            if (destination[0] != values[index] || copied != values[index]) return false;
            destination[0] = copied = 0;
            frame[0] = address(code);
            context[0xA8 / 4] = context[0x180 / 4] = 0;
            if (!tkom::vm::SetAddBatch(engine, true, false)) return false;
            const uint32_t before = tkom::vm::AddBatchExtraInstructions();
            run(context, thread, frame, 0);
            if (!tkom::vm::SetAddBatch(engine, false)) return false;
            if (destination[0] != values[index] || copied != values[index] || frame[0] != expected_ip ||
                context[0xA8 / 4] != expected_steps || tkom::vm::AddBatchExtraInstructions() - before != 1)
                return false;
        }
    }
    std::puts("Retail VM opcode 51: 72 scalar array reads match the original, including fused copy");
    return true;
}

static bool CheckNativeVmProgram(const wchar_t* game_root) {
    TKOM_GameProfile* profile = nullptr;
    if (TKOM_OpenGameProfile(game_root, TKOM_GAME_PRODUCTION_1, &profile) != TKOM_OK)
        return false;
    TKOM_CloseGameProfile(profile);
    const auto path = std::wstring(game_root) + L"\\Enforce3_ltcg.dll";
    HMODULE engine = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!engine) return false;
    if (!CheckNativeCompareBranches(engine)) { FreeLibrary(engine); return false; }
    for (const uint32_t head : {30u, 54u, 55u, 60u, 63u, 64u, 66u, 67u}) {
        if (!CheckNativeMixedBatch(engine, head)) { FreeLibrary(engine); return false; }
    }
    std::puts("Retail mixed VM batches: 13,200 arithmetic, copy, MXCSR, alias and branch comparisons passed with verified fusion");
    if (!CheckNativeScalarArrayReads(engine)) { FreeLibrary(engine); return false; }
    if (!CheckNativeAddBatch(engine)) { FreeLibrary(engine); return false; }
    if (!CheckNativeStaticCall(engine) || !CheckNativeStaticCall(engine, true)) { FreeLibrary(engine); return false; }
    std::puts("Retail ScriptContext::Run: static and instance script calls, callee and return match");
    if (!CheckNativeVectorReturns(engine)) { FreeLibrary(engine); return false; }
    if (!CheckNativeScalarReturns(engine)) { FreeLibrary(engine); return false; }
    if (!CheckNativeFrames(engine)) { FreeLibrary(engine); return false; }
    std::puts("Retail PopCall: 64 scalar and 16 mixed vector restorations match");
    using NativeRun = void (__thiscall*)(void*, void*, void*, int);
    const auto run = reinterpret_cast<NativeRun>(reinterpret_cast<uintptr_t>(engine) + 0x10BA60);
    struct Arena { uint32_t values[4]; uint32_t descriptor[4]; } arena{{5, 0, 0, 1}, {}};
    auto& values = arena.values;
    const auto address = [](const void* pointer) {
        return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(pointer));
    };
    uint32_t code[] = {
        0x814, address(&values[0]),
        0xC29, address(&values[1]), address(&values[0]),
        0xFFFB040E,
        0x1036, address(&values[0]), address(&values[3]), address(&values[2]),
        0x401, 0
    };
    uint32_t context[0x200 / 4]{};
    uint32_t thread[0x1C30 / 4]{};
    uint32_t function[0x30 / 4]{};
    uint32_t module[0x90 / 4]{};
    uint32_t instance_slot = 0;
    uint32_t frame[6] = {address(code), address(function), 0, 0, 0, 0};
    context[0x128 / 4] = address(&instance_slot);
    context[0x184 / 4] = address(thread);
    thread[0x20 / 4] = 5; // Native stop handler's existing terminal state.
    function[0x20 / 4] = address(module);
    run(context, thread, frame, 0);
    const bool native_ok = values[0] == 0 && values[2] == 1 &&
        context[0xA8 / 4] == 17 && frame[0] == address(code) + 44;
    auto& descriptor = arena.descriptor;
    descriptor[0] = address(values);
    reinterpret_cast<uint8_t*>(descriptor)[10] = 2;
    reinterpret_cast<uint8_t*>(descriptor)[14] = 4;
    uint32_t stack_program[] = {
        0x00020815, address(descriptor),
        0x813, address(&values[0]),
        0x00020819, address(descriptor),
        0x401, 0
    };
    values[0] = 7;
    values[1] = 13;
    context[0xA8 / 4] = 0;
    context[0x180 / 4] = 0;
    frame[0] = address(stack_program);
    run(context, thread, frame, 0);
    const bool native_stack_ok = values[0] == 7 && values[1] == 13 &&
        thread[0x2C / 4] == 0 && thread[0x30 / 4] == 0x20002 &&
        thread[0x34 / 4] == 7 && thread[0x38 / 4] == 13 &&
        context[0xA8 / 4] == 4 && frame[0] == address(stack_program) + 28;
    FreeLibrary(engine);
    if (!native_ok || !native_stack_ok) return false;
    values[0] = 7;
    uint32_t captured_stack[16]{};
    tkom::vm::State stack_state;
    stack_state.stack = captured_stack;
    stack_state.stack_capacity = 16;
    bool stack_fallback = false;
    if (tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(stack_program),
            sizeof(stack_program), {address(&arena), reinterpret_cast<uint8_t*>(&arena), sizeof(arena)},
            100, stack_state, stack_fallback) != TKOM_OK || !stack_fallback ||
        stack_state.instruction_offset != 24 || stack_state.instructions_executed != 3 ||
        stack_state.stack_depth != thread[0x2C / 4] || values[0] != 7 || values[1] != 13 ||
        std::memcmp(captured_stack, thread + 0x30 / 4, 3 * sizeof(uint32_t)))
        return false;
    values[0] = 5;
    values[1] = 0;
    values[2] = 0;
    tkom::vm::State state;
    bool fallback = false;
    return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
        {address(values), reinterpret_cast<uint8_t*>(values), sizeof(values)},
        100, state, fallback) == TKOM_OK && fallback && values[0] == 0 && values[2] == 1 &&
        state.instruction_offset == 40 && state.instructions_executed == 16;
}

static bool CheckVmReturnTransitions() {
    // A caller instruction of length 8, followed by increment and an
    // unsupported boundary. The callee returns at offset 20.
    const uint32_t code[] = {0x806, 0, 0x813, 0x4000, 0x4FF, 0x408};
    uint32_t variable = 7;
    tkom::vm::NativeThread thread{};
    thread.stack_depth = 2;
    thread.frames[1].instruction_or_code_word = 0x100000;
    thread.frames[1].instance = 0x1234;
    thread.frames[2].copied_from_thread_0x2C = 1;
    tkom::vm::State state;
    uint32_t stack[4]{};
    state.stack = stack;
    state.stack_capacity = 4;
    state.thread = &thread;
    state.bytecode_address = 0x100000;
    state.instruction_offset = 20;
    bool fallback = false;
    const auto run = [&] {
        return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
            {0x4000, reinterpret_cast<uint8_t*>(&variable), sizeof(variable)}, 10, state, fallback);
    };
    if (run() != TKOM_OK || !fallback || variable != 8 || thread.stack_depth != 1 ||
        state.instruction_offset != 16 || state.instructions_executed != 2 ||
        state.stack_depth != 1 || state.current_instance != 0x1234 ||
        thread.frames[1].instruction_or_code_word != 0x100010)
        return false;
    state.instruction_offset = 20;
    thread.frames[1].zeroed_on_push = 1;
    if (run() != TKOM_OK || !fallback || thread.stack_depth != 1 || state.instructions_executed)
        return false;
    uint8_t restored_descriptor[24]{};
    state.restore_tables.groups[0] = {restored_descriptor, 1};
    const uint32_t saved_value = 0xDEADBEEF;
    std::memcpy(reinterpret_cast<uint8_t*>(&thread) + 0x34, &saved_value, sizeof(saved_value));
    uint32_t restored_value = 0;
    const auto result = run();
    std::memcpy(&restored_value, restored_descriptor, sizeof(restored_value));
    return result == TKOM_OK && !fallback && state.returned &&
        thread.stack_depth == 0 && state.instructions_executed == 1 &&
        restored_value == saved_value;
}

static bool CheckVmLoopResume() {
    const uint32_t code[] = {
        0x814, 0x4000,                    // decrement counter
        0xC29, 0x4004, 0x4000,            // compare counter with zero
        0xFFFB040E,                       // branch if not equal, -5 dwords
        0x813, 0x4008,                    // increment completion count
        0x4FF
    };
    uint32_t memory[3] = {5, 0, 0};
    tkom::vm::State state;
    bool fallback = false;
    const auto run = [&](uint32_t budget) {
        return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(code), sizeof(code),
            {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)}, budget, state, fallback);
    };
    if (run(7) != TKOM_OK || fallback || memory[0] != 2 || memory[2] != 0 ||
        state.instruction_offset != 8 || state.instructions_executed != 7)
        return false;
    return run(20) == TKOM_OK && fallback && memory[0] == 0 && memory[2] == 1 &&
        state.instruction_offset == 32 && state.instructions_executed == 9 &&
        state.comparison_flags == 0x40;
}

static bool CheckCapturedVmBlock() {
    // copy, int->float, float->int, compare, branch-if-equal, unsupported.
    const uint32_t words[] = {
        0x00000C1E, 0x4000, 0x4004,
        0x00000C25, 0x4004, 0x4008,
        0x00000C26, 0x4008, 0x400C,
        0x00000C29, 0x400C, 0x4004,
        0x0002040D, 0x000004FF, 0x000004FF
    };
    uint32_t memory[4] = {12345, 0, 0, 0};
    tkom::vm::State state;
    bool fallback = false;
    if (tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(words),
            sizeof(words), {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)},
            20, state, fallback) != TKOM_OK ||
        !fallback || state.instruction_offset != 56 ||
        state.instructions_executed != 5 || state.comparison_flags != 0x40 ||
        memory[1] != 12345 || memory[2] != 0x4640E400 || memory[3] != 12345)
        return false;
    // Resume preserves flags and memory at the unsupported boundary.
    const auto saved = state;
    if (tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(words),
            sizeof(words), {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)},
            20, state, fallback) != TKOM_OK || !fallback ||
        state.instruction_offset != saved.instruction_offset ||
        state.instructions_executed != 0 || state.comparison_flags != saved.comparison_flags)
        return false;

    const uint32_t compare[] = {0xC29, 0x4000, 0x4004, 0x4FF};
    memory[0] = 1;
    memory[1] = 0x80000000;
    state = {};
    if (tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(compare),
            sizeof(compare), {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)},
            1, state, fallback) != TKOM_OK || state.comparison_flags != 0)
        return false; // Native SUB wraps 0x80000000 - 1 to 0x7FFFFFFF.

    const uint32_t unresolved[] = {0xC1E, 12, 0x4004, 0x4FF};
    state = {};
    const uint32_t previous = memory[1];
    return tkom::vm::RunCapturedBlock(reinterpret_cast<const uint8_t*>(unresolved),
        sizeof(unresolved), {0x4000, reinterpret_cast<uint8_t*>(memory), sizeof(memory)},
        1, state, fallback) == TKOM_OK && fallback &&
        state.instruction_offset == 0 && state.instructions_executed == 0 &&
        memory[1] == previous;
}

static bool CheckNativeJobOnce() {
    tkom::NativeJobOnce job;
    int calls = 0;
    const auto write_once = [&] { ++calls; return 73; };
    if (job.run(write_once) != 73 || job.result() != 73 || job.run(write_once) != 73 || calls != 1)
        return false;
    job.reset();
    for (int attempt = 0; attempt < 2; ++attempt) {
        try {
            job.run([&]() -> int { ++calls; throw 27; });
            return false;
        } catch (int failure) {
            if (failure != 27) return false;
        }
    }
    return calls == 2;
}

#if defined(_M_IX86)
static bool CheckRetailSortHandoff(const wchar_t* game_root, TKOM_Scheduler* scheduler) {
    TKOM_GameProfile* profile = nullptr;
    if (TKOM_OpenGameProfile(game_root, TKOM_GAME_PRODUCTION_1, &profile) != TKOM_OK) return false;
    TKOM_CloseGameProfile(profile);
    const auto path = std::wstring(game_root) + L"\\Enforce3_ltcg.dll";
    const auto engine = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!engine) return false;

    struct Key { uint32_t words[19]; };
    struct Entry { uint32_t group; const Key* key; int32_t depth; };
    struct Descriptor { uint32_t unused0; Entry* entries; uint32_t unused8; uint32_t count; };
    struct Job { void* vtable; Descriptor* descriptor; };
    using NativeCallback = int(__thiscall*)(Job*);
    struct Context {
        Job job;
        NativeCallback callback;
        tkom::NativeJobOnce once;
        uint32_t calls;
        DWORD tid;
    };
    static_assert(sizeof(Entry) == 12 && offsetof(Descriptor, count) == 12 && sizeof(Job) == 8);
    const auto callback = reinterpret_cast<NativeCallback>(reinterpret_cast<uintptr_t>(engine) + 0x1B4BD0);

    constexpr uint32_t count = 1024;
    std::array<Key, count> keys{};
    std::array<Entry, count> input{};
    for (uint32_t i = 0; i < count; ++i) {
        keys[i].words[16] = (i * 43) % 29;
        keys[i].words[18] = (i * 31) % 37;
        input[i] = {(i * 11) % 5, &keys[i], static_cast<int32_t>((i * 17) % 9) - 4};
    }
    auto expected = input;
    auto actual = input;
    Descriptor native_descriptor{0, expected.data(), 0, count};
    Job native_job{nullptr, &native_descriptor};
    const int native_result = callback(&native_job);
    Descriptor worker_descriptor{0, actual.data(), 0, count};
    Context context{{nullptr, &worker_descriptor}, callback, {}, 0, 0};
    const TKOM_TaskDesc task{[](void* raw) {
        auto& job = *static_cast<Context*>(raw);
        job.once.run([&] {
            ++job.calls;
            job.tid = GetCurrentThreadId();
            return job.callback(&job.job);
        });
    }, &context, TKOM_PRIORITY_NORMAL, 0};

    TKOM_TaskGraph* graph = nullptr;
    const bool submitted = TKOM_SubmitGraph(scheduler, &task, 1, nullptr, 0, &graph) == TKOM_OK;
    bool ok = false;
    if (submitted) {
        ok = TKOM_WaitGraph(graph, UINT32_MAX) == TKOM_OK && context.once.result() == native_result &&
            context.calls == 1 && context.tid != GetCurrentThreadId() &&
            std::memcmp(expected.data(), input.data(), sizeof(input)) != 0 &&
            std::memcmp(expected.data(), actual.data(), sizeof(actual)) == 0;
        ok = TKOM_DestroyGraph(graph) == TKOM_OK && ok;
    }
    FreeLibrary(engine);
    return ok;
}
#endif

static bool CheckWorkerDescriptions() {
    using GetDescription = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    auto get_description = reinterpret_cast<GetDescription>(
        GetProcAddress(GetModuleHandleW(L"Kernel32.dll"), "GetThreadDescription"));
    if (!get_description)
        get_description = reinterpret_cast<GetDescription>(
            GetProcAddress(GetModuleHandleW(L"KernelBase.dll"), "GetThreadDescription"));

    struct Probe {
        std::atomic<uint32_t>* started;
        GetDescription get_description;
        DWORD tid = 0;
        wchar_t name[64]{};
    };
    std::atomic<uint32_t> started{0};
    std::array<Probe, 3> probes{};
    std::array<TKOM_TaskDesc, 3> tasks{};
    for (size_t i = 0; i < probes.size(); ++i) {
        probes[i].started = &started;
        probes[i].get_description = get_description;
        tasks[i] = {[](void* raw) {
            auto& probe = *static_cast<Probe*>(raw);
            probe.tid = GetCurrentThreadId();
            PWSTR description = nullptr;
            if (probe.get_description && SUCCEEDED(probe.get_description(GetCurrentThread(), &description))
                    && description) {
                wcsncpy_s(probe.name, description, _TRUNCATE);
                LocalFree(description);
            }
            probe.started->fetch_add(1, std::memory_order_release);
            const auto deadline = GetTickCount64() + 5000;
            while (probe.started->load(std::memory_order_acquire) != 3 && GetTickCount64() < deadline)
                SwitchToThread();
        }, &probes[i], TKOM_PRIORITY_NORMAL, 0};
    }

    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.worker_count = 3;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_SORT, &scheduler) != TKOM_OK) return false;
    TKOM_TaskGraph* graph = nullptr;
    bool ok = TKOM_SubmitGraph(scheduler, tasks.data(), static_cast<uint32_t>(tasks.size()),
        nullptr, 0, &graph) == TKOM_OK;
    if (ok) {
        ok = TKOM_WaitGraph(graph, UINT32_MAX) == TKOM_OK;
        ok = TKOM_DestroyGraph(graph) == TKOM_OK && ok;
    }
    ok = TKOM_DestroyScheduler(scheduler) == TKOM_OK && ok;
    if (!ok || probes[0].tid == 0 || probes[1].tid == 0 || probes[2].tid == 0 ||
        probes[0].tid == probes[1].tid || probes[0].tid == probes[2].tid || probes[1].tid == probes[2].tid)
        return false;

    if (get_description) {
        for (const wchar_t* expected :
            {L"Rebirth.Sort.Worker.01", L"Rebirth.Sort.Worker.02", L"Rebirth.Sort.Worker.03"}) {
            bool found = false;
            for (const auto& probe : probes) found = found || std::wcscmp(probe.name, expected) == 0;
            if (!found) return false;
        }
        std::puts("Windows thread descriptions: three distinct Rebirth.Sort workers verified");
    }
    return true;
}

static bool CheckWorkerOnlySnapshot(const TKOM_AabbSnapshot* snapshot,
    const std::vector<TKOM_Aabb>& queries, const std::vector<uint32_t>& expected) {
    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.worker_count = 1;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateScheduler(&config, &scheduler) != TKOM_OK) return false;
    GrowthContext gate{};
    const TKOM_TaskDesc blocker{GrowthRootTask, &gate, TKOM_PRIORITY_HIGH, 0};
    TKOM_TaskGraph* blocker_graph = nullptr;
    bool ok = TKOM_SubmitGraph(scheduler, &blocker, 1, nullptr, 0, &blocker_graph) == TKOM_OK;
    const auto deadline = GetTickCount64() + 5000;
    while (ok && !gate.root_started.load(std::memory_order_acquire) && GetTickCount64() < deadline)
        Sleep(1);
    ok = ok && gate.root_started.load(std::memory_order_acquire);
    std::vector<uint32_t> result(queries.size(), UINT32_MAX);
    TKOM_AabbQueryBatch* batch = nullptr;
    if (ok) {
        ok = TKOM_SubmitAabbSnapshotQueries(scheduler, snapshot, queries.data(),
            static_cast<uint32_t>(queries.size()), result.data(), &batch) == TKOM_OK;
    }
    if (ok) {
        ok = TKOM_WaitAabbQueryBatch(batch, 0) == TKOM_ERROR_TIMEOUT &&
            TKOM_DestroyAabbQueryBatch(batch) == TKOM_ERROR_BUSY;
        for (auto count : result) if (count != UINT32_MAX) ok = false;
    }
    gate.release_root.store(true, std::memory_order_release);
    if (batch) {
        if (TKOM_WaitAabbQueryBatch(batch, UINT32_MAX) != TKOM_OK || result != expected) ok = false;
        if (TKOM_DestroyAabbQueryBatch(batch) != TKOM_OK) ok = false;
    }
    if (blocker_graph) {
        if (TKOM_WaitGraph(blocker_graph, UINT32_MAX) != TKOM_OK) ok = false;
        if (TKOM_DestroyGraph(blocker_graph) != TKOM_OK) ok = false;
    }
    if (TKOM_DestroyScheduler(scheduler) != TKOM_OK) ok = false;
    return ok;
}

static bool CheckEngineBatches(TKOM_Scheduler* scheduler) {
    constexpr uint32_t transform_count = 24577;
    std::vector<float> input(transform_count * 16), serial(transform_count * 12), parallel(serial.size());
    std::vector<float> restored_serial(input.size()), restored_parallel(input.size());
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = static_cast<float>(static_cast<int>(i % 41) - 20) / 7.0f;
    if (TKOM_BulletTransformsToMatrix43Batch(nullptr, input.data(), serial.data(), transform_count) != TKOM_OK ||
        TKOM_BulletTransformsToMatrix43Batch(scheduler, input.data(), parallel.data(), transform_count) != TKOM_OK ||
        std::memcmp(serial.data(), parallel.data(), serial.size() * sizeof(float)) != 0 ||
        TKOM_BulletMatrices43ToTransformsBatch(nullptr, serial.data(), restored_serial.data(), transform_count) != TKOM_OK ||
        TKOM_BulletMatrices43ToTransformsBatch(scheduler, parallel.data(), restored_parallel.data(), transform_count) != TKOM_OK ||
        std::memcmp(restored_serial.data(), restored_parallel.data(), input.size() * sizeof(float)) != 0 ||
        TKOM_BulletTransformsToMatrix43Batch(scheduler, input.data(), input.data(), transform_count) != TKOM_ERROR_INVALID_ARGUMENT)
        return false;

    constexpr uint32_t box_count = 2048, query_count = 1031;
    std::vector<TKOM_Aabb> boxes(box_count), queries(query_count);
    for (uint32_t i = 0; i < box_count; ++i) {
        const auto x = static_cast<float>(i % 64);
        const auto y = static_cast<float>(i / 64);
        boxes[i] = {{x, y, 0}, {x + 1, y + 1, 1}};
    }
    for (uint32_t i = 0; i < query_count; ++i) {
        const float x = static_cast<float>(i % 60) + 1;
        const auto y = static_cast<float>(i / 60) + 1;
        queries[i] = {{x, y, 1}, {x, y, 2}};
    }
    queries[query_count - 2] = {{0, 0, 0}, {128, 128, 128}};
    queries.back() = {{-10, -10, -10}, {-5, -5, -5}};
    std::vector<uint32_t> result(query_count, UINT32_MAX);
    if (TKOM_CountAabbOverlapsBatch(scheduler, boxes.data(), box_count, queries.data(), query_count,
            result.data()) != TKOM_OK || result.back() != 0)
        return false;
    if (result[query_count - 2] != box_count) return false;
    for (uint32_t i = 0; i + 2 < query_count; ++i)
        if (result[i] != 4) return false;

    TKOM_AabbSnapshot* snapshot = nullptr;
    if (TKOM_CreateAabbSnapshot(boxes.data(), box_count, &snapshot) != TKOM_OK || !snapshot)
        return false;
    // The index owns its inputs and both query paths must match the linear scan.
    for (auto& box : boxes) box = {{-100, -100, -100}, {-99, -99, -99}};
    std::vector<uint32_t> indexed(query_count, UINT32_MAX);
    std::vector<uint32_t> indexed_serial(query_count, UINT32_MAX);
    const bool index_equal =
        TKOM_QueryAabbSnapshot(scheduler, snapshot, queries.data(), query_count, indexed.data()) == TKOM_OK &&
        TKOM_QueryAabbSnapshot(nullptr, snapshot, queries.data(), query_count, indexed_serial.data()) == TKOM_OK &&
        indexed == result && indexed_serial == result &&
        CheckWorkerOnlySnapshot(snapshot, queries, result);
    TKOM_DestroyAabbSnapshot(snapshot);
    if (!index_equal) return false;
    const TKOM_Aabb invalid_box{{2, 0, 0}, {1, 0, 0}};
    if (TKOM_CreateAabbSnapshot(&invalid_box, 1, &snapshot) != TKOM_ERROR_INVALID_ARGUMENT || snapshot)
        return false;
    if (TKOM_CreateAabbSnapshot(nullptr, 0, &snapshot) != TKOM_OK || !snapshot) return false;
    const auto empty_result = TKOM_QueryAabbSnapshot(scheduler, snapshot,
        queries.data(), query_count, indexed.data());
    TKOM_DestroyAabbSnapshot(snapshot);
    if (empty_result != TKOM_OK) return false;
    for (auto count : indexed) if (count != 0) return false;
    if (TKOM_CountAabbOverlapsBatch(scheduler, nullptr, 0, queries.data(), query_count, result.data()) != TKOM_OK)
        return false;
    for (auto count : result) if (count != 0) return false;
    const uint8_t loop[] = {2, 4, 0, 0};
    const uint8_t unsupported[] = {0, 0, 0, 0};
    constexpr uint32_t control_count = 1025;
    std::vector<TKOM_EnforceControlRequest> requests(control_count);
    std::vector<TKOM_EnforceControlBatchResult> outcomes(control_count);
    for (uint32_t i = 0; i < control_count; ++i)
        requests[i] = {loop, static_cast<uint32_t>(sizeof(loop)), 0, 128 + i % 11, 0};
    requests[7].bytecode = unsupported;
    requests.back().instruction_offset = sizeof(loop);
    if (TKOM_EnforceRunControlFlowBatch(scheduler, requests.data(), outcomes.data(), control_count) != TKOM_OK)
        return false;
    for (uint32_t i = 0; i < control_count; ++i) {
        TKOM_EnforceControlResult expected{};
        const auto& request = requests[i];
        const auto status = TKOM_EnforceRunControlFlow(request.bytecode, request.bytecode_size,
            request.instruction_offset, request.comparison_flags, request.instruction_budget, &expected);
        const auto& actual = outcomes[i];
        if (actual.status != static_cast<uint32_t>(status) ||
            actual.control.instruction_offset != expected.instruction_offset ||
            actual.control.instructions_executed != expected.instructions_executed ||
            actual.control.stopped_on_unsupported_opcode != expected.stopped_on_unsupported_opcode)
            return false;
    }
    std::puts("V3 Bullet, snapshot AABB and VM control batches match serial results");
    return true;
}

static bool CheckEntityTransformBatch(TKOM_Scheduler* scheduler) {
    constexpr uint32_t count = 4097;
    std::vector<float> local(static_cast<size_t>(count) * 12);
    std::vector<float> parent(local.size());
    std::vector<float> serial(local.size()), parallel(local.size());
    std::vector<float> cached(local.size(), -77.0f);
    std::vector<uint32_t> generations(count), committed(count, 0);
    for (uint32_t index = 0; index < count; ++index) {
        generations[index] = index + 1;
        const size_t base = static_cast<size_t>(index) * 12;
        local[base + 0] = 1.0f; local[base + 1] = 0.1f; local[base + 2] = 0.2f;
        local[base + 3] = static_cast<float>(index) * 0.01f;
        local[base + 4] = -0.3f; local[base + 5] = 0.8f; local[base + 6] = 0.4f;
        local[base + 7] = static_cast<float>(index) * -0.02f;
        local[base + 8] = 0.5f; local[base + 9] = -0.6f; local[base + 10] = 0.7f;
        local[base + 11] = 1.0f + static_cast<float>(index) * 0.03f;
        parent[base + 0] = 0.9f; parent[base + 1] = 0.0f; parent[base + 2] = 0.1f;
        parent[base + 3] = static_cast<float>(index % 13) * 0.25f;
        parent[base + 4] = 0.2f; parent[base + 5] = 0.95f; parent[base + 6] = 0.0f;
        parent[base + 7] = static_cast<float>(index % 7) * -0.5f;
        parent[base + 8] = 0.0f; parent[base + 9] = 0.3f; parent[base + 10] = 1.0f;
        parent[base + 11] = static_cast<float>(index % 5) * 0.125f;
    }
    if (TKOM_UpdateEntityTransformsBatch(nullptr, local.data(), parent.data(), count,
            serial.data(), nullptr, nullptr) != TKOM_OK ||
        TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), count,
            parallel.data(), nullptr, nullptr) != TKOM_OK ||
        std::memcmp(serial.data(), parallel.data(), serial.size() * sizeof(float)) != 0)
        return false;

    if (TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), count,
            cached.data(), generations.data(), committed.data()) != TKOM_OK ||
        std::memcmp(cached.data(), parallel.data(), cached.size() * sizeof(float)) != 0)
        return false;
    const auto before = cached;
    local[7 * 12 + 3] += 4.0f;
    generations[7]++;
    if (TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), count,
            cached.data(), generations.data(), committed.data()) != TKOM_OK ||
        std::memcmp(cached.data(), before.data(), 7 * 12 * sizeof(float)) != 0 ||
        std::memcmp(cached.data() + 8 * 12, before.data() + 8 * 12,
            (count - 8) * 12 * sizeof(float)) != 0 ||
        std::memcmp(cached.data() + 7 * 12, parallel.data() + 7 * 12, 12 * sizeof(float)) == 0)
        return false;

    if (TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), count,
            cached.data(), generations.data(), generations.data()) != TKOM_ERROR_INVALID_ARGUMENT ||
        TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), count,
            cached.data(), generations.data(), reinterpret_cast<uint32_t*>(cached.data())) != TKOM_ERROR_INVALID_ARGUMENT ||
        TKOM_UpdateEntityTransformsBatch(nullptr, local.data(), nullptr, count,
            local.data(), nullptr, nullptr) != TKOM_ERROR_INVALID_ARGUMENT ||
        TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), count,
            local.data(), nullptr, nullptr) != TKOM_ERROR_INVALID_ARGUMENT ||
        TKOM_UpdateEntityTransformsBatch(scheduler, local.data(), parent.data(), 1,
            cached.data(), generations.data(), nullptr) != TKOM_ERROR_INVALID_ARGUMENT)
        return false;
    std::puts("World transform capture/compute/commit: 4,097 entities, serial/worker and dirty-generation paths match");
    return true;
}

int wmain(int argc, wchar_t** argv) {
    if (!CheckCodePatchTransactions()) return Fail("fail-closed code patch transaction and recovery");
    std::puts("code patch transaction: install/restore faults recover or retain retryable state");
    if (!CheckVmReturnTransitions()) return Fail("VM return, caller resume and cleanup fallback");
    if (!CheckVmInstanceVariables()) return Fail("VM instance variable resolution and null fallback");
    if (!CheckVmStack()) return Fail("VM stack save, restore and boundary transitions");
    if (!CheckVmFloatArithmetic()) return Fail("VM floating arithmetic and MXCSR");
    if (!CheckVmLoopResume()) return Fail("VM countdown loop and budget resume");
    if (!CheckVmArithmetic()) return Fail("VM arithmetic, aliasing and branch sequences");
    if (!CheckVmConversions()) return Fail("VM SSE conversion results and MXCSR");
    if (!CheckCapturedVmBlock()) return Fail("Captured VM data and branch transitions");
    if (!CheckEnforceBranchHandler()) return Fail("Enforce opcode 14 branch behavior");
    std::puts("Enforce opcode 14 branch condition and target: 1,792 x86 comparisons passed");
    if (!CheckEnforceControlSequences()) return Fail("Enforce control-flow opcode sequences");
    std::puts("Enforce control-flow opcodes 2 and 9-14: sequences and condition matrix passed");
    if (!CheckSpatialReference()) return Fail("Spatial reference tree transitions");
    if (!CheckLiveWorkerGrowth()) return Fail("live worker-pool growth under dependent queue pressure");
    if (!CheckWorkerDescriptions()) return Fail("Windows worker descriptions and thread identities");
    if (!CheckNativeJobOnce()) return Fail("native callback executes once after success or failure");
    std::puts("worker-pool growth during active graph: 1,024 dependent tasks completed exactly once");
    std::printf("%s\n", TKOM_GetVersion());
    TKOM_CpuTopology topology{}; topology.struct_size = sizeof(topology);
    if (TKOM_GetCpuTopology(&topology) != TKOM_OK || !topology.logical_processors || !topology.physical_cores)
        return Fail("CPU topology detection");
    std::printf("topology logical=%u physical=%u recommended-workers=%u\n",
        topology.logical_processors, topology.physical_cores, topology.recommended_workers);

    void* aligned = TKOM_Allocate(257, 64);
    if (!aligned || reinterpret_cast<uintptr_t>(aligned) % 64) return Fail("aligned allocator");
    TKOM_Free(aligned);
    if (TKOM_Allocate(32, 3) != nullptr) return Fail("reject invalid alignment");

    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config); config.worker_count = 2;
    config.flags = TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    std::atomic<int> logs{0}; config.log_function = CountLog; config.log_context = &logs;
    TKOM_Scheduler* scheduler = nullptr;
    if (TKOM_CreateScheduler(&config, &scheduler) != TKOM_OK || !scheduler) return Fail("create worker scheduler");
    if (TKOM_LogMessage(scheduler, 1, "test log") != TKOM_OK || logs.load() != 1) return Fail("logging callback");
    if (!CheckBulletConstraintBatchAdapter(scheduler)) return Fail("Bullet MT constraint batching");
    std::puts("Bullet MT adapter: deterministic conflict-free constraint phases executed exactly once");
    if (!CheckBulletTaskSchedulerAdapter(scheduler)) return Fail("Bullet btITaskScheduler adapter");
    std::puts("Bullet btITaskScheduler adapter: parallelFor and deterministic parallelSum ranges executed once");
    if (!CheckBulletIslandAdapter(scheduler)) return Fail("Bullet simulation island adapter");
    std::puts("Bullet simulation islands: 3 independent connected components dispatched exactly once");
    if (!CheckEngineBatches(scheduler)) return Fail("V3 physics and spatial batches");
    if (!CheckEntityTransformBatch(scheduler)) return Fail("World entity transform batch equivalence");
    TKOM_SchedulerConfig worker_only_config{};
    worker_only_config.struct_size = sizeof(worker_only_config);
    worker_only_config.worker_count = 2;
    worker_only_config.flags = TKOM_SCHEDULER_WORKER_ONLY_BATCHES;
    TKOM_Scheduler* worker_only_scheduler = nullptr;
    if (TKOM_CreateScheduler(&worker_only_config, &worker_only_scheduler) != TKOM_OK)
        return Fail("create worker-only batch scheduler");
    const bool worker_only_ok = CheckEngineBatches(worker_only_scheduler);
    if (TKOM_DestroyScheduler(worker_only_scheduler) != TKOM_OK || !worker_only_ok)
        return Fail("worker-only Bullet, AABB and VM batch equivalence");
    std::puts("Worker-only snapshot submission leaves outputs untouched while the worker is blocked");
    if (TKOM_SetWorkerCount(scheduler, 4) != TKOM_OK || TKOM_GetWorkerCount(scheduler) != 4)
        return Fail("dynamic worker-pool growth");
    if (TKOM_SetWorkerCount(scheduler, 3) != TKOM_ERROR_NOT_SUPPORTED)
        return Fail("reject unsafe live pool shrink");
    std::printf("worker-count-after-growth=%u\n", TKOM_GetWorkerCount(scheduler));

    constexpr uint32_t fanout_count = 64;
    FanoutContext fanout;
    TKOM_TaskDesc fanout_tasks[fanout_count + 1]{};
    TKOM_TaskDependency fanout_edges[fanout_count]{};
    fanout_tasks[0] = {RootTask, &fanout, TKOM_PRIORITY_HIGH, 0};
    for (uint32_t i = 0; i < fanout_count; ++i) {
        fanout_tasks[i + 1] = {FanoutTask, &fanout, (i % 3), 0};
        fanout_edges[i] = {0, i + 1};
    }
    TKOM_TaskGraph* graph = nullptr;
    if (TKOM_SubmitGraph(scheduler, fanout_tasks, fanout_count + 1, fanout_edges, fanout_count, &graph) != TKOM_OK)
        return Fail("submit fanout DAG");
    if (TKOM_WaitGraph(graph, 10000) != TKOM_OK) return Fail("wait fanout DAG");
    if (fanout.finished.load() != static_cast<int>(fanout_count) || fanout.dependency_errors.load()) return Fail("DAG dependency/exactly-once check");
    if (topology.logical_processors > 1 && fanout.maximum_active.load() < 2) return Fail("worker parallelism");
    std::printf("fanout completed=%d max-simultaneous=%d\n", fanout.finished.load(), fanout.maximum_active.load());
    if (TKOM_DestroyGraph(graph) != TKOM_OK) return Fail("destroy fanout graph");

    TKOM_TaskDesc cycle_tasks[2] = {{RootTask, &fanout, TKOM_PRIORITY_NORMAL, 0}, {RootTask, &fanout, TKOM_PRIORITY_NORMAL, 0}};
    TKOM_TaskDependency cycle_edges[2] = {{0, 1}, {1, 0}};
    graph = nullptr;
    if (TKOM_SubmitGraph(scheduler, cycle_tasks, 2, cycle_edges, 2, &graph) != TKOM_ERROR_INVALID_ARGUMENT || graph)
        return Fail("reject cyclic DAG");

    TKOM_TaskDesc throwing_task{ThrowTask, nullptr, TKOM_PRIORITY_NORMAL, 0};
    if (TKOM_SubmitGraph(scheduler, &throwing_task, 1, nullptr, 0, &graph) != TKOM_OK) return Fail("submit exception graph");
    if (TKOM_WaitGraph(graph, 10000) != TKOM_ERROR_INTERNAL) return Fail("surface callback exception");
    TKOM_TaskGraphStats stats{}; stats.struct_size = sizeof(stats);
    if (TKOM_GetGraphStats(graph, &stats) != TKOM_OK || stats.completed_count != 1 || stats.failed_count != 1)
        return Fail("exception statistics");
    if (TKOM_DestroyGraph(graph) != TKOM_OK) return Fail("destroy exception graph");

    graph = nullptr;
    if (TKOM_SubmitReusableTask(scheduler, &throwing_task, &graph) != TKOM_OK ||
        TKOM_WaitGraph(graph, 10000) != TKOM_ERROR_INTERNAL)
        return Fail("reusable task reports the first callback failure");
    auto* const reusable_slot = graph;
    std::atomic<int> reusable_runs{0};
    TKOM_TaskDesc reusable_task{};
    reusable_task.function = [](void* context) { static_cast<std::atomic<int>*>(context)->fetch_add(1); };
    reusable_task.context = &reusable_runs;
    reusable_task.priority = TKOM_PRIORITY_NORMAL;
    for (int i = 0; i < 128; ++i) {
        if (TKOM_SubmitReusableTask(scheduler, &reusable_task, &graph) != TKOM_OK || graph != reusable_slot ||
            TKOM_WaitGraph(graph, 10000) != TKOM_OK || TKOM_GetGraphStats(graph, &stats) != TKOM_OK ||
            stats.task_count != 1 || stats.completed_count != 1 || stats.failed_count != 0)
            return Fail("reusable task clears completion and failure state");
    }
    if (reusable_runs.load() != 128 || TKOM_DestroyGraph(graph) != TKOM_OK)
        return Fail("reused slot executes every callback exactly once");
    TKOM_TaskDesc independent[32]{};
    for (auto& task : independent) task = reusable_task;
    graph = nullptr;
    if (TKOM_SubmitGraph(scheduler, independent, 32, nullptr, 0, &graph) != TKOM_OK ||
        TKOM_WaitGraph(graph, 10000) != TKOM_OK || reusable_runs.load() != 160 ||
        TKOM_DestroyGraph(graph) != TKOM_OK)
        return Fail("batched roots complete exactly once");

    std::atomic<int> sequence{0}, sequence_errors{0};
    StepContext step_contexts[3] = {{&sequence, 0, &sequence_errors}, {&sequence, 1, &sequence_errors}, {&sequence, 2, &sequence_errors}};
    TKOM_TaskDesc steps[3] = {{StepTask, &step_contexts[0], TKOM_PRIORITY_NORMAL, 0},
        {StepTask, &step_contexts[1], TKOM_PRIORITY_NORMAL, 0}, {StepTask, &step_contexts[2], TKOM_PRIORITY_NORMAL, 0}};
    TKOM_TaskDependency step_edges[2] = {{0, 1}, {1, 2}};
    TKOM_SchedulerConfig sequential_config{}; sequential_config.struct_size = sizeof(sequential_config);
    sequential_config.flags = TKOM_SCHEDULER_SEQUENTIAL;
    TKOM_Scheduler* sequential = nullptr;
    if (TKOM_CreateScheduler(&sequential_config, &sequential) != TKOM_OK || TKOM_GetWorkerCount(sequential) != 0)
        return Fail("create sequential scheduler");
    if (TKOM_SetWorkerCount(sequential, 1) != TKOM_ERROR_NOT_SUPPORTED)
        return Fail("reject worker growth on sequential scheduler");
    if (TKOM_SubmitGraph(sequential, steps, 3, step_edges, 2, &graph) != TKOM_OK) return Fail("submit sequential DAG");
    if (TKOM_WaitGraph(graph, 1000) != TKOM_OK || sequence_errors.load() || sequence.load() != 3)
        return Fail("sequential dependency order");
    if (TKOM_DestroyGraph(graph) != TKOM_OK || TKOM_DestroyScheduler(sequential) != TKOM_OK)
        return Fail("sequential cleanup");

    TKOM_TaskDesc slow_task{SlowTask, nullptr, TKOM_PRIORITY_NORMAL, 0};
    if (TKOM_SubmitGraph(scheduler, &slow_task, 1, nullptr, 0, &graph) != TKOM_OK) return Fail("submit shutdown-drain task");
    if (TKOM_WaitGraph(graph, 0) != TKOM_ERROR_TIMEOUT) return Fail("graph timeout");
#if defined(_M_IX86)
    if (argc > 1) {
        if (!CheckRetailSortHandoff(argv[1], scheduler)) return Fail("retail sort worker handoff");
        std::puts("Retail sort: 1,024 entries match byte-for-byte, exactly one worker callback");
    }
#endif
    if (TKOM_DestroyScheduler(scheduler) != TKOM_OK) return Fail("graceful scheduler shutdown");
    if (TKOM_WaitGraph(graph, 1000) != TKOM_OK || TKOM_DestroyGraph(graph) != TKOM_OK)
        return Fail("shutdown drains active work");

    TKOM_GameProfile* profile = nullptr;
    TKOM_RemoteRequest remote_request{};
    remote_request.magic = TKOM_REMOTE_REQUEST_MAGIC;
    remote_request.command = TKOM_REMOTE_QUERY_DBVT;
    if (TKOM_RemoteControl(&remote_request) != TKOM_ERROR_INCOMPATIBLE_HOST ||
        remote_request.result != TKOM_ERROR_INCOMPATIBLE_HOST)
        return Fail("remote native feature refuses a non-game host");
    remote_request.command = TKOM_REMOTE_SET_PIPELINE_SORT;
    remote_request.value = 1;
    if (TKOM_RemoteControl(&remote_request) != TKOM_ERROR_INCOMPATIBLE_HOST ||
        remote_request.result != TKOM_ERROR_INCOMPATIBLE_HOST)
        return Fail("pipeline-sort adapter refuses activation on a non-game host");
    remote_request.command = TKOM_REMOTE_SET_ENTITY_MATRIX_CACHE;
    remote_request.value = 1;
    if (TKOM_RemoteControl(&remote_request) != TKOM_ERROR_INCOMPATIBLE_HOST ||
        remote_request.result != TKOM_ERROR_INCOMPATIBLE_HOST)
        return Fail("entity matrix replacement refuses activation on a non-game host");
    remote_request.command = TKOM_REMOTE_ENTITY_TRANSFORM_CHAIN_STATS;
    if (TKOM_RemoteControl(&remote_request) != TKOM_ERROR_INCOMPATIBLE_HOST ||
        remote_request.result != TKOM_ERROR_INCOMPATIBLE_HOST)
        return Fail("entity transform chain refuses inspection on a non-game host");
    if (argc > 1) {
#if defined(_M_IX86)
        if (!CheckNativeVmProgram(argv[1])) return Fail("Native ScriptContext Run program comparison");
        std::puts("Retail ScriptContext::Run: arithmetic loop and native stack program passed");
        if (!CheckRetailSpatialTransitions(argv[1]))
            return Fail("Spatial reference differs from retail tree transitions");
        std::puts("Retail AABB tree: 72 native topology and bounds comparisons passed");
#endif

        if (!CheckBulletMatrixAdapters(argv[1], L"Enforce3_ltcg.dll", 0x90EE0, 0x91120))
            return Fail("Bullet transform adapters match the retail engine byte-for-byte");
        if (!CheckBulletMatrixAdapters(argv[1], L"Enforce3.dll", 0x99820, 0x98D80))
            return Fail("Bullet transform adapters match the development engine byte-for-byte");
        if (!CheckBulletTransformOffsetAdapter(argv[1], L"Enforce3_ltcg.dll", 0x90F80) ||
            !CheckBulletTransformOffsetAdapter(argv[1], L"Enforce3.dll", 0x998C0))
            return Fail("Bullet transform offset adapter differs from the native engine");
        std::puts("Bullet btTransform <-> Matrix43 (+offset): 10,000 bit-exact comparisons passed for retail and DEV");
        std::ifstream engine(std::wstring(argv[1]) + L"\\Enforce3_ltcg.dll", std::ios::binary);
        if (!engine) return Fail("open retail engine for patch-site verification");
        engine.seekg(0x32E5CC, std::ios::beg);
        unsigned char patch_site[3]{};
        engine.read(reinterpret_cast<char*>(patch_site), sizeof(patch_site));
        if (engine.gcount() != sizeof(patch_site) || patch_site[0] != 0xC1 ||
            patch_site[1] != 0xFA || patch_site[2] != 0x05)
            return Fail("retail DBVT patch-site bytes");
        if (TKOM_SetVmAddBatch(1) != TKOM_ERROR_INCOMPATIBLE_HOST)
            return Fail("reject VM dispatch integration outside validated game host");
        if (TKOM_SetDbvtMaintenanceRate(1) != TKOM_ERROR_INCOMPATIBLE_HOST)
            return Fail("native patch refuses a non-game host");
        TKOM_RemoteRequest transform_request{};
        transform_request.magic = TKOM_REMOTE_REQUEST_MAGIC;
        transform_request.command = TKOM_REMOTE_SET_BULLET_TRANSFORM;
        transform_request.value = 1;
        if (TKOM_RemoteControl(&transform_request) != TKOM_ERROR_INCOMPATIBLE_HOST ||
            transform_request.result != TKOM_ERROR_INCOMPATIBLE_HOST)
            return Fail("Bullet transform patch refuses a non-game host");
        std::puts("DBVT and Bullet transform patch sites verified; runtime patches rejected in non-game host");
    }
    if (TKOM_OpenGameProfile(L"Z:\\definitely-not-a-TKOM-install", TKOM_GAME_UNKNOWN, &profile) != TKOM_ERROR_INCOMPATIBLE_HOST || profile)
        return Fail("reject unknown binary profile");
    if (argc > 1) {
        if (TKOM_OpenGameProfile(argv[1], TKOM_GAME_PRODUCTION_1, &profile) != TKOM_OK || !profile) return Fail("recognize exact retail install");
        TKOM_GameProfileInfo info{}; info.struct_size = sizeof(info);
        if (TKOM_GetGameProfileInfo(profile, &info) != TKOM_OK || info.variant != TKOM_GAME_PRODUCTION_1)
            return Fail("retail binary profile details");
        void* resolved = nullptr;
        if (TKOM_ResolveValidatedExport(profile, "?__ActivateCopyProtection__@@YAXXZ", &resolved) != TKOM_ERROR_INCOMPATIBLE_HOST || resolved)
            return Fail("resolver rejects an unverified host process");
        TKOM_CloseGameProfile(profile); profile = nullptr;
        if (TKOM_OpenGameProfile(argv[1], TKOM_GAME_DEVELOPMENT_1, &profile) != TKOM_OK || !profile) return Fail("recognize exact development install");
        info = {}; info.struct_size = sizeof(info);
        if (TKOM_GetGameProfileInfo(profile, &info) != TKOM_OK || info.variant != TKOM_GAME_DEVELOPMENT_1)
            return Fail("development binary profile details");
        TKOM_CloseGameProfile(profile); profile = nullptr;
        std::puts("retail + dev SHA-256 profiles verified; export resolution rejects this non-game process");
    }
    std::puts("PASS: scheduler, work stealing, dependencies, sequential fallback, errors, memory, shutdown, binary rejection");
    return 0;
}
