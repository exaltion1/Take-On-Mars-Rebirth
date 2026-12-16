#define TKOMCORE_BUILD
#include "OpaqueBatchGather.h"
#include "OpaqueGatherTelemetry.h"

#include <cstring>

namespace tkom::render {

static bool Overlaps(const void* a, size_t a_bytes, const void* b, size_t b_bytes) {
    if (!a_bytes || !b_bytes) return false;
    const uintptr_t x = reinterpret_cast<uintptr_t>(a);
    const uintptr_t y = reinterpret_cast<uintptr_t>(b);
    return x <= y ? y - x < a_bytes : x - y < b_bytes;
}

static bool ValidRecordBuffers(const GatherKey* keys, const GatherRecord* snapshot, uint32_t count,
    const uint32_t* order, const GatherRecord* output) {
    if (!keys || !snapshot || !order || !output || count > 4096) return false;
    const size_t key_bytes = count * sizeof(*keys);
    const size_t record_bytes = count * sizeof(*snapshot);
    const size_t order_bytes = count * sizeof(*order);
    return !Overlaps(snapshot, record_bytes, output, record_bytes) &&
        !Overlaps(order, order_bytes, snapshot, record_bytes) &&
        !Overlaps(order, order_bytes, output, record_bytes) &&
        !Overlaps(order, order_bytes, keys, key_bytes) &&
        !Overlaps(output, record_bytes, keys, key_bytes);
}

static uint32_t HashGatherKey(const GatherKey& key) {
    uint32_t hash = key.key * 0x9E3779B1u;
    hash = (hash ^ key.flags) * 0x9E3779B1u;
    hash = (hash ^ key.material) * 0x9E3779B1u;
    hash = (hash ^ key.renderer) * 0x9E3779B1u;
    return hash ^ key.group_cap;
}

uint32_t EstimateGatherRunDraws(uint32_t count, uint32_t group_cap) {
    if (!count) return 0;
    if (!group_cap) group_cap = 1;
    if (group_cap > 1024) group_cap = 1024;
    const uint32_t full = count / group_cap;
    const uint32_t remainder = count % group_cap;
    return full * ((group_cap + 53u) / 54u) + (remainder + 53u) / 54u;
}

GatherCacheDecision GatherOrderCache::Find(const void* list, const GatherKey* keys,
    uint32_t count, uint64_t hash) const {
    if (!list || !keys || list_ != list || count_ != count || hash_ != hash ||
        decision_ == GatherCacheDecision::miss) return GatherCacheDecision::miss;
    for (uint32_t i = 0; i < count; ++i) {
        if (!SameGatherKey(keys_[i], keys[i]))
            return GatherCacheDecision::miss;
    }
    return decision_;
}

void GatherOrderCache::Store(const void* list, const GatherKey* keys, uint32_t count, uint64_t hash,
    GatherCacheDecision decision, const uint32_t* order, uint32_t before, uint32_t after, uint32_t moved) {
    if (!list || !keys || count > 4096 || decision == GatherCacheDecision::miss ||
        (decision == GatherCacheDecision::reordered && !order)) {
        Clear();
        return;
    }
    std::memcpy(keys_, keys, count * sizeof(*keys));
    if (decision == GatherCacheDecision::reordered)
        std::memcpy(order_, order, count * sizeof(*order));
    list_ = list;
    hash_ = hash;
    count_ = count;
    decision_ = decision;
    before_ = before;
    after_ = after;
    moved_ = moved;
}

void GatherOrderCache::Clear() {
    list_ = nullptr;
    count_ = 0;
    decision_ = GatherCacheDecision::miss;
}

uint32_t GatherCompatibleOrder(const GatherKey* keys, uint32_t count, uint32_t* order) {
    if (!keys || !order || count > 4096) return 0;
    if (count && SameGatherKey(keys[0], keys[count - 1])) {
        uint32_t i = 1;
        while (i < count && SameGatherKey(keys[0], keys[i])) ++i;
        if (i == count) {
            for (i = 0; i < count; ++i) order[i] = i;
            return 0;
        }
    }
    struct Slot { GatherKey key; uint32_t first; uint8_t used; };
    static Slot slots[8192];
    static uint32_t first_seen[4096];
    static uint32_t cursor[4096];
    std::memset(slots, 0, sizeof(slots));
    uint32_t adjacent_splits = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (i != 0 && !SameGatherKey(keys[i], keys[i - 1]))
            ++adjacent_splits;
        uint32_t slot = HashGatherKey(keys[i]);
        slot &= 8191u;
        while (slots[slot].used && !SameGatherKey(slots[slot].key, keys[i]))
            slot = (slot + 1u) & 8191u;
        if (!slots[slot].used) {
            slots[slot].used = 1;
            slots[slot].key = keys[i];
            slots[slot].first = i;
        }
        first_seen[i] = slots[slot].first;
    }
    std::memset(cursor, 0, count * sizeof(uint32_t));
    for (uint32_t i = 0; i < count; ++i) ++cursor[first_seen[i]];
    uint32_t running = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t n = cursor[i];
        cursor[i] = running;
        running += n;
    }
    for (uint32_t i = 0; i < count; ++i)
        order[cursor[first_seen[i]]++] = i;
    uint32_t gathered_splits = 0;
    for (uint32_t i = 1; i < count; ++i) {
        const GatherKey& previous = keys[order[i - 1]];
        const GatherKey& current = keys[order[i]];
        if (!SameGatherKey(current, previous))
            ++gathered_splits;
    }
    return adjacent_splits > gathered_splits ? adjacent_splits - gathered_splits : 0;
}

} // namespace tkom::render

#if defined(_M_IX86)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <tlhelp32.h>

#include <atomic>
#include <array>

namespace tkom::render {
namespace {

constexpr uint32_t kBuilderRva = 0x1B6240;
constexpr uint32_t kReturnRva = 0x1B64D2;
constexpr uint32_t kWaitForRva = 0x142D60;
constexpr uint32_t kRenderInstancesRva = 0x121560;
constexpr uint32_t kPatch = 8;
constexpr uint32_t kMaxRecords = 4096;
constexpr uint8_t kPrologue[kPatch] = {0x55, 0x8B, 0xEC, 0xB8, 0x28, 0x10, 0x00, 0x00};
constexpr uint8_t kReturn[3] = {0xC2, 0x0C, 0x00};
constexpr uint8_t kWaitForPrologue[16] = {
    0x55, 0x8B, 0xEC, 0x56, 0x57, 0x8B, 0x7D, 0x08,
    0x8B, 0xF1, 0x83, 0xFF, 0xFF, 0x75, 0x08, 0x5F
};
constexpr uint8_t kBuilderWaitPrefix[16] = {
    0x8B, 0x47, 0x0C, 0x85, 0xC0, 0x0F, 0x84, 0x6E,
    0x02, 0x00, 0x00, 0x83, 0xF8, 0x01, 0x76, 0x11
};
constexpr uint8_t kBuilderWaitCall[10] = {0xFF, 0x77, 0x10, 0x8B, 0x49, 0x34, 0xE8, 0xEB, 0xCA, 0xF8};
constexpr uint8_t kRendererPrologue[16] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C, 0x83, 0x7D,
    0x0C, 0x02, 0x8B, 0x45, 0x18, 0x0F, 0x95, 0x45
};
constexpr uint8_t kRendererCap[6] = {0x83, 0xFF, 0x36, 0x0F, 0x47, 0xFA};

using Record = GatherRecord;

struct ListHead {
    uint32_t reserved0;
    Record* records;
    uint32_t reserved8;
    uint32_t count;
    uint32_t sort_ticket;
};

uint8_t* engine = nullptr;
uint8_t original[kPatch]{};
ListHead* swapped_list = nullptr;
Record* saved_records = nullptr;
Record gathered_records[kMaxRecords];
Record snapshot_records[kMaxRecords];
GatherKey gathered_keys[kMaxRecords];
uint32_t gathered_order[kMaxRecords];
std::atomic<uint32_t> active{0};
std::atomic<uint32_t> installed{0};
std::atomic<uint32_t> gathered_calls{0};
std::atomic<uint32_t> fallback_calls{0};
std::atomic<uint32_t> saved_splits{0};
std::atomic<uint64_t> original_batches{0};
std::atomic<uint64_t> gathered_batches{0};
std::atomic<uint64_t> instances_moved{0};
std::atomic<uint64_t> draws_avoided{0};
std::atomic<uint64_t> gather_us{0};
std::atomic<uint64_t> worker_tasks{0};
std::atomic<uint64_t> worker_records{0};
std::atomic<uint64_t> render_consumed_records{0};
std::atomic<uint64_t> parallel_candidate_lists{0};
std::atomic<uint64_t> reject_input{0};
std::atomic<uint64_t> reject_device_state{0};
std::atomic<uint64_t> reject_context{0};
std::atomic<uint64_t> reject_no_reorder{0};
std::atomic<uint64_t> reject_no_draw_savings{0};
std::atomic<uint64_t> reject_adaptive{0};
std::atomic<uint64_t> reject_state_masks[16]{};
std::atomic<uint64_t> reject_state_unavailable{0};
std::atomic<uint64_t> reject_list{0}, reject_reentrant{0}, reject_count{0}, reject_record_range{0};
std::atomic<uint64_t> cache_no_reorder_hits{0}, cache_no_savings_hits{0}, cache_reordered_hits{0};
std::atomic<uint64_t> worker_prepared_consumed{0};
std::atomic<uint64_t> reject_sort_wait{0}, sort_wait_calls{0};
std::atomic<uint64_t> reject_material_unreadable{0}, reject_material_noninstanced{0}, reject_material_unverified{0};
std::atomic<uint64_t> reject_order_contract{0};
std::atomic<uint64_t> device_state_samples{0};
constexpr bool kPass7OrderContractVerified = false;
std::atomic<uint32_t> last_device_state{0};
std::atomic<uint32_t> last_device_state_valid{0};
HANDLE telemetry_mapping = nullptr;
OpaqueGatherTelemetry* telemetry_view = nullptr;
std::atomic_flag telemetry_writer = ATOMIC_FLAG_INIT;
uint32_t swapped_count = 0;
bool swapped_prepared_by_workers = false;
GatherOrderCache gather_cache;

constexpr uint32_t kGatherWorkers = 4;
constexpr uint32_t kParallelThreshold = 4096;
constexpr uint32_t kHashSlots = 8192;
constexpr uint32_t kChunkHashSlots = 4096;
static_assert(kChunkHashSlots > kMaxRecords / 2, "chunk hash table must retain an empty slot");
struct GroupSlot {
    GatherKey key;
    uint32_t group;
    uint8_t used;
};
struct ParallelChunk {
    const GatherKey* keys;
    uint32_t* group_ids;
    uint32_t (*chunk_offsets)[kMaxRecords];
    uint32_t* output;
    const Record* snapshot;
    Record* records_output;
    uint32_t count;
    uint32_t chunk;
    uint32_t workers;
};
GroupSlot group_slots[kHashSlots]{};
GroupSlot chunk_group_slots[kGatherWorkers][kChunkHashSlots]{};
GatherKey chunk_group_keys[kGatherWorkers][kMaxRecords]{};
uint32_t chunk_group_counts[kGatherWorkers][kMaxRecords]{};
uint32_t chunk_group_to_global[kGatherWorkers][kMaxRecords]{};
uint32_t chunk_unique_counts[kGatherWorkers]{};
uint32_t chunk_adjacent_splits[kGatherWorkers]{};
uint32_t group_ids[kMaxRecords]{};
uint32_t group_counts[kMaxRecords]{};
uint32_t group_bases[kMaxRecords]{};
uint32_t chunk_offsets[kGatherWorkers][kMaxRecords]{};
ParallelChunk parallel_chunks[kGatherWorkers]{};
TKOM_TaskGraph* parallel_graphs[kGatherWorkers]{};
TKOM_Scheduler* render_scheduler = nullptr;
TKOM_Scheduler* graph_scheduler = nullptr;
uint32_t active_group_count = 0;

uint32_t ClampTelemetry(uint64_t value) {
    return value > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(value);
}

void WriteTelemetry(bool enabled) {
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&telemetry_view->sequence));
    telemetry_view->magic = kOpaqueGatherTelemetryMagic;
    telemetry_view->version = kOpaqueGatherTelemetryVersion;
    telemetry_view->struct_size = sizeof(OpaqueGatherTelemetry);
    telemetry_view->enabled = enabled ? 1u : 0u;
    telemetry_view->gathered_calls = gathered_calls.load();
    telemetry_view->fallback_calls = fallback_calls.load();
    telemetry_view->original_batches = ClampTelemetry(original_batches.load());
    telemetry_view->gathered_batches = ClampTelemetry(gathered_batches.load());
    telemetry_view->instances_moved = ClampTelemetry(instances_moved.load());
    telemetry_view->draws_avoided = ClampTelemetry(draws_avoided.load());
    telemetry_view->gather_cpu_us = ClampTelemetry(gather_us.load());
    telemetry_view->worker_tasks = ClampTelemetry(worker_tasks.load());
    telemetry_view->worker_records = ClampTelemetry(worker_records.load());
    telemetry_view->render_consumed_records = ClampTelemetry(render_consumed_records.load());
    telemetry_view->submission_saved_us = 0;
    telemetry_view->parallel_candidate_lists = ClampTelemetry(parallel_candidate_lists.load());
    telemetry_view->reject_input = ClampTelemetry(reject_input.load());
    telemetry_view->reject_device_state = ClampTelemetry(reject_device_state.load());
    telemetry_view->reject_context = ClampTelemetry(reject_context.load());
    telemetry_view->reject_no_reorder = ClampTelemetry(reject_no_reorder.load());
    telemetry_view->reject_no_draw_savings = ClampTelemetry(reject_no_draw_savings.load());
    telemetry_view->reject_adaptive = ClampTelemetry(reject_adaptive.load());
    const uint32_t device_state = last_device_state.load();
    telemetry_view->device_state_valid = last_device_state_valid.load();
    telemetry_view->blend_enabled = device_state & 1u;
    telemetry_view->z_enabled = (device_state >> 1) & 1u;
    telemetry_view->z_write_enabled = (device_state >> 2) & 1u;
    telemetry_view->stencil_enabled = (device_state >> 3) & 1u;
    for (uint32_t i = 0; i < 16; ++i)
        telemetry_view->reject_state_masks[i] = ClampTelemetry(reject_state_masks[i].load());
    telemetry_view->reject_state_unavailable = ClampTelemetry(reject_state_unavailable.load());
    telemetry_view->reject_list = ClampTelemetry(reject_list.load());
    telemetry_view->reject_reentrant = ClampTelemetry(reject_reentrant.load());
    telemetry_view->reject_count = ClampTelemetry(reject_count.load());
    telemetry_view->reject_record_range = ClampTelemetry(reject_record_range.load());
    telemetry_view->cache_no_reorder_hits = ClampTelemetry(cache_no_reorder_hits.load());
    telemetry_view->cache_no_savings_hits = ClampTelemetry(cache_no_savings_hits.load());
    telemetry_view->cache_reordered_hits = ClampTelemetry(cache_reordered_hits.load());
    telemetry_view->worker_prepared_consumed = ClampTelemetry(worker_prepared_consumed.load());
    telemetry_view->reject_sort_wait = ClampTelemetry(reject_sort_wait.load());
    telemetry_view->sort_wait_calls = ClampTelemetry(sort_wait_calls.load());
    telemetry_view->reject_material_unreadable = ClampTelemetry(reject_material_unreadable.load());
    telemetry_view->reject_material_noninstanced = ClampTelemetry(reject_material_noninstanced.load());
    telemetry_view->reject_material_unverified = ClampTelemetry(reject_material_unverified.load());
    telemetry_view->reject_order_contract = ClampTelemetry(reject_order_contract.load());
    telemetry_view->device_state_samples = ClampTelemetry(device_state_samples.load());
    MemoryBarrier();
    InterlockedIncrement(reinterpret_cast<volatile LONG*>(&telemetry_view->sequence));
}

void PublishTelemetry(bool enabled) {
    if (telemetry_writer.test_and_set(std::memory_order_acquire)) return;
    if (telemetry_view) WriteTelemetry(enabled);
    telemetry_writer.clear(std::memory_order_release);
}

bool CreateTelemetryMapping() {
    if (telemetry_view) return true;
    wchar_t name[96]{};
    if (swprintf_s(name, L"Local\\TKOM-Rebirth-OpaqueGather-%lu", GetCurrentProcessId()) < 0)
        return false;
    telemetry_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
        0, sizeof(OpaqueGatherTelemetry), name);
    if (!telemetry_mapping) return false;
    telemetry_view = static_cast<OpaqueGatherTelemetry*>(MapViewOfFile(
        telemetry_mapping, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(OpaqueGatherTelemetry)));
    if (!telemetry_view) {
        CloseHandle(telemetry_mapping);
        telemetry_mapping = nullptr;
        return false;
    }
    std::memset(telemetry_view, 0, sizeof(*telemetry_view));
    PublishTelemetry(true);
    return true;
}

void DestroyTelemetryMapping() {
    while (telemetry_writer.test_and_set(std::memory_order_acquire)) Sleep(0);
    if (telemetry_view) WriteTelemetry(false);
    if (telemetry_view) UnmapViewOfFile(telemetry_view);
    if (telemetry_mapping) CloseHandle(telemetry_mapping);
    telemetry_view = nullptr;
    telemetry_mapping = nullptr;
    telemetry_writer.clear(std::memory_order_release);
}

void __cdecl ClassifyChunk(void* raw) {
    auto& work = *static_cast<ParallelChunk*>(raw);
    auto* slots = chunk_group_slots[work.chunk];
    auto* keys = chunk_group_keys[work.chunk];
    auto* counts = chunk_group_counts[work.chunk];
    std::memset(slots, 0, sizeof(chunk_group_slots[work.chunk]));
    uint32_t groups = 0;
    uint32_t splits = 0;
    const uint32_t begin = work.count * work.chunk / work.workers;
    const uint32_t end = work.count * (work.chunk + 1) / work.workers;
    for (uint32_t i = begin; i < end; ++i) {
        const GatherKey& key = work.keys[i];
        if (i && !SameGatherKey(key, work.keys[i - 1])) ++splits;
        uint32_t slot = HashGatherKey(key) & (kChunkHashSlots - 1u);
        while (slots[slot].used && !SameGatherKey(slots[slot].key, key))
            slot = (slot + 1u) & (kChunkHashSlots - 1u);
        if (!slots[slot].used) {
            slots[slot].used = 1;
            slots[slot].key = key;
            slots[slot].group = groups;
            keys[groups] = key;
            counts[groups++] = 0;
        }
        const uint32_t group = slots[slot].group;
        work.group_ids[i] = group;
        ++counts[group];
    }
    chunk_unique_counts[work.chunk] = groups;
    chunk_adjacent_splits[work.chunk] = splits;
    ++worker_tasks;
}

void __cdecl ScatterChunk(void* raw) {
    auto& work = *static_cast<ParallelChunk*>(raw);
    uint32_t* row = work.chunk_offsets[work.chunk];
    const uint32_t begin = work.count * work.chunk / work.workers;
    const uint32_t end = work.count * (work.chunk + 1) / work.workers;
    for (uint32_t i = begin; i < end; ++i) {
        const uint32_t group = chunk_group_to_global[work.chunk][work.group_ids[i]];
        const uint32_t destination = row[group]++;
        work.output[destination] = i;
        if (work.snapshot) work.records_output[destination] = work.snapshot[i];
    }
    ++worker_tasks;
    worker_records += end - begin;
}

bool RunGatherTasks(TKOM_Scheduler* scheduler, const GatherKey* keys, uint32_t count,
    uint32_t workers, bool scatter, uint32_t* order, const Record* snapshot, Record* records_output) {
    TKOM_TaskDesc tasks[kGatherWorkers]{};
    uint32_t submitted = 0;
    for (uint32_t i = 0; i < workers; ++i) {
        parallel_chunks[i].count = count;
        parallel_chunks[i].keys = keys;
        parallel_chunks[i].chunk = i;
        parallel_chunks[i].workers = workers;
        parallel_chunks[i].group_ids = group_ids;
        parallel_chunks[i].chunk_offsets = chunk_offsets;
        parallel_chunks[i].output = order;
        parallel_chunks[i].snapshot = snapshot;
        parallel_chunks[i].records_output = records_output;
        tasks[i].function = scatter ? ScatterChunk : ClassifyChunk;
        tasks[i].context = &parallel_chunks[i];
        tasks[i].priority = TKOM_PRIORITY_HIGH;
        if (graph_scheduler && graph_scheduler != scheduler) break;
        const TKOM_Result result = TKOM_SubmitReusableTask(scheduler, &tasks[i], &parallel_graphs[i]);
        if (result != TKOM_OK) break;
        graph_scheduler = scheduler;
        ++submitted;
    }
    bool ok = submitted == workers;
    for (uint32_t i = 0; i < submitted; ++i) {
        if (TKOM_WaitGraph(parallel_graphs[i], UINT32_MAX) != TKOM_OK) ok = false;
    }
    return ok;
}

bool CreateGatherScheduler() {
    if (render_scheduler) return true;
    TKOM_CpuTopology topology{};
    topology.struct_size = sizeof(topology);
    if (TKOM_GetCpuTopology(&topology) != TKOM_OK || topology.recommended_workers < 2) return false;
    TKOM_SchedulerConfig config{};
    config.struct_size = sizeof(config);
    config.worker_count = topology.recommended_workers < kGatherWorkers ?
        topology.recommended_workers : kGatherWorkers;
    config.flags = TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK;
    if (TKOM_CreateSchedulerForFamily(&config, TKOM_WORKER_RENDER, &render_scheduler) != TKOM_OK) {
        render_scheduler = nullptr;
        return false;
    }
    if (TKOM_GetWorkerCount(render_scheduler) >= 2) return true;
    TKOM_DestroyScheduler(render_scheduler);
    render_scheduler = nullptr;
    return false;
}

TKOM_Result DestroyGatherGraphs(TKOM_Scheduler* scheduler) {
    if (graph_scheduler && graph_scheduler != scheduler) return TKOM_ERROR_INVALID_ARGUMENT;
    for (auto& graph : parallel_graphs) {
        if (graph) {
            const TKOM_Result wait_result = TKOM_WaitGraph(graph, UINT32_MAX);
            if (wait_result != TKOM_OK) return wait_result;
            const TKOM_Result destroy_result = TKOM_DestroyGraph(graph);
            if (destroy_result != TKOM_OK) return destroy_result;
            graph = nullptr;
        }
    }
    graph_scheduler = nullptr;
    return TKOM_OK;
}

TKOM_Result DestroyGatherScheduler() {
    if (!render_scheduler) return TKOM_OK;
    const TKOM_Result graphs_result = DestroyGatherGraphs(render_scheduler);
    if (graphs_result != TKOM_OK) return graphs_result;
    const TKOM_Result scheduler_result = TKOM_DestroyScheduler(render_scheduler);
    if (scheduler_result == TKOM_OK) render_scheduler = nullptr;
    return scheduler_result;
}

bool Readable(const void* address, size_t bytes) {
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !VirtualQuery(address, &info, sizeof(info))) return false;
    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t region = reinterpret_cast<uintptr_t>(info.BaseAddress);
    if (info.State != MEM_COMMIT) return false;
    if (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    if (start < region || start - region > info.RegionSize) return false;
    return bytes <= info.RegionSize - (start - region);
}

bool ReadFlags(uint32_t context, uint32_t& flags) {
    if (context > UINT32_MAX - 0x43u) return false;
    if (!Readable(reinterpret_cast<const void*>(context + 0x40), sizeof(flags))) return false;
    flags = *reinterpret_cast<const uint32_t*>(context + 0x40);
    return true;
}

enum class MaterialEligibility { eligible, unreadable, noninstanced, unverified };

MaterialEligibility ReadMaterialEligibility(uint32_t mesh, GatherKey& key) {
    if (mesh > UINT32_MAX - 0x3Bu ||
        !Readable(reinterpret_cast<const void*>(mesh + 0x30u), 0x0Cu))
        return MaterialEligibility::unreadable;
    const uint32_t material = *reinterpret_cast<const uint32_t*>(mesh + 0x30u);
    uint32_t cap = *reinterpret_cast<const uint32_t*>(mesh + 0x38u);
    if (material > UINT32_MAX - 0x1Fu ||
        !Readable(reinterpret_cast<const void*>(material + 0x0Cu), 0x14u))
        return MaterialEligibility::unreadable;
    const uint32_t renderer = *reinterpret_cast<const uint32_t*>(material + 0x0Cu);
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(material + 0x1Cu);
    if (!MaterialAlreadyInstanced(flags)) return MaterialEligibility::noninstanced;
    if (!Readable(reinterpret_cast<const void*>(renderer), sizeof(uint32_t)))
        return MaterialEligibility::unreadable;
    const uint32_t vtable = *reinterpret_cast<const uint32_t*>(renderer);
    if (vtable > UINT32_MAX - 0x53u ||
        !Readable(reinterpret_cast<const void*>(vtable + 0x50u), sizeof(uint32_t)))
        return MaterialEligibility::unreadable;
    const uint32_t method = *reinterpret_cast<const uint32_t*>(vtable + 0x50u);
    if (method != reinterpret_cast<uint32_t>(engine + kRenderInstancesRva))
        return MaterialEligibility::unverified;
    if (!cap) cap = 1;
    if (cap > 1024) cap = 1024;
    key.material = material;
    key.renderer = renderer;
    key.group_cap = cap;
    return MaterialEligibility::eligible;
}

class SuspendedThreads {
public:
    ~SuspendedThreads() { Resume(); }
    bool SuspendAllExceptCurrent(uintptr_t target) {
        const DWORD self = GetCurrentThreadId();
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE) return false;
        THREADENTRY32 item{};
        item.dwSize = sizeof(item);
        bool ok = Thread32First(snapshot, &item) != FALSE;
        while (ok) {
            if (item.th32OwnerProcessID == GetCurrentProcessId() && item.th32ThreadID != self &&
                count < threads.size()) {
                HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                    FALSE, item.th32ThreadID);
                if (thread) {
                    threads[count] = thread;
                    ++count;
                }
            }
            ok = Thread32Next(snapshot, &item) != FALSE;
        }
        CloseHandle(snapshot);
        for (size_t i = 0; i < count; ++i) {
            if (SuspendThread(threads[i]) == static_cast<DWORD>(-1)) return false;
            suspended[i] = true;
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            if (!GetThreadContext(threads[i], &context)) return false;
            if (context.Eip >= target && context.Eip < target + kPatch) return false;
        }
        return true;
    }
    void Resume() {
        while (count) {
            const size_t index = --count;
            if (suspended[index]) ResumeThread(threads[index]);
            CloseHandle(threads[index]);
            threads[index] = nullptr;
            suspended[index] = false;
        }
    }
private:
    std::array<HANDLE, 4096> threads{};
    std::array<bool, 4096> suspended{};
    size_t count = 0;
};

bool ModuleMatches(uint8_t* module) {
    if (!module) return false;
    uint32_t native_global = 0;
    std::memcpy(&native_global, module + 0x1B6266, sizeof(native_global));
    return std::memcmp(module + kBuilderRva, kPrologue, kPatch) == 0 &&
        std::memcmp(module + kReturnRva, kReturn, sizeof(kReturn)) == 0 &&
        std::memcmp(module + kWaitForRva, kWaitForPrologue, sizeof(kWaitForPrologue)) == 0 &&
        std::memcmp(module + 0x1B6254, kBuilderWaitPrefix, sizeof(kBuilderWaitPrefix)) == 0 &&
        module[0x1B6264] == 0x8B && module[0x1B6265] == 0x0D &&
        native_global == reinterpret_cast<uint32_t>(module + 0x4EE7E4) &&
        std::memcmp(module + 0x1B626A, kBuilderWaitCall, sizeof(kBuilderWaitCall)) == 0 &&
        module[0x1B6274] == 0xFF &&
        std::memcmp(module + kRenderInstancesRva, kRendererPrologue, sizeof(kRendererPrologue)) == 0 &&
        std::memcmp(module + 0x1215AE, kRendererCap, sizeof(kRendererCap)) == 0;
}

extern "C" {
uint8_t* opaque_trampoline = nullptr;
void* opaque_saved_return = nullptr;
volatile LONG opaque_depth = 0;
void __cdecl OpaqueGatherPrepare(void* list);
void __cdecl OpaqueGatherRestore();
void __cdecl OpaqueGatherEntry();
void __cdecl OpaqueGatherAfter();
}

void JumpTo(uint8_t*& cursor, const uint8_t* target) {
    *cursor++ = 0xE9;
    const uint32_t displacement = reinterpret_cast<uint32_t>(target) -
        reinterpret_cast<uint32_t>(cursor + sizeof(uint32_t));
    std::memcpy(cursor, &displacement, sizeof(displacement));
    cursor += sizeof(uint32_t);
}

bool BuildTrampoline(uint8_t* module) {
    opaque_trampoline = static_cast<uint8_t*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!opaque_trampoline) return false;
    std::memcpy(opaque_trampoline, module + kBuilderRva, kPatch);
    uint8_t* cursor = opaque_trampoline + kPatch;
    JumpTo(cursor, module + kBuilderRva + kPatch);
    return FlushInstructionCache(GetCurrentProcess(), opaque_trampoline, 32) != FALSE;
}

bool DeviceStateAllowsReorder(uint32_t& rejected_mask, bool& observed) {
    rejected_mask = 0;
    observed = false;
    last_device_state_valid.store(0);
    if (!engine || !Readable(engine + 0x4F0A10, sizeof(void*))) return false;
    auto* state = *reinterpret_cast<uint8_t* const*>(engine + 0x4F0A10);
    if (!state || !Readable(state + 0x50, sizeof(void*))) return false;
    void* device = *reinterpret_cast<void**>(state + 0x50);
    if (!device || !Readable(device, sizeof(void*))) return false;
    auto** vtable = *reinterpret_cast<void***>(device);
    if (!vtable || reinterpret_cast<uintptr_t>(vtable) > UINT32_MAX - 59u * sizeof(void*) ||
        !Readable(vtable + 58, sizeof(void*))) return false;
    HMODULE d3d9 = GetModuleHandleW(L"d3d9.dll");
    MEMORY_BASIC_INFORMATION info{};
    if (!d3d9 || !VirtualQuery(vtable[58], &info, sizeof(info)) || info.AllocationBase != d3d9)
        return false;
    using GetState = long (__stdcall*)(void*, unsigned, unsigned*);
    auto get_state = reinterpret_cast<GetState>(vtable[58]);
    unsigned blend = 1, zenable = 0, zwrite = 0, stencil = 1;
    if (get_state(device, 27, &blend) < 0) return false;
    if (get_state(device, 7, &zenable) < 0) return false;
    if (get_state(device, 14, &zwrite) < 0) return false;
    if (get_state(device, 52, &stencil) < 0) return false;
    last_device_state.store((blend ? 1u : 0u) | (zenable ? 2u : 0u) |
        (zwrite ? 4u : 0u) | (stencil ? 8u : 0u));
    last_device_state_valid.store(1);
    rejected_mask = OpaqueRejectedStateMask(blend, zenable, zwrite, stencil);
    observed = true;
    return rejected_mask == 0;
}

bool WaitForNativeSort(uint32_t ticket) {
    if (ticket == UINT32_MAX) return true;
    if (!engine || !Readable(engine + 0x4EE7E4, sizeof(void*))) return false;
    auto* context = *reinterpret_cast<uint8_t* const*>(engine + 0x4EE7E4);
    if (!context || reinterpret_cast<uintptr_t>(context) > UINT32_MAX - 0x37u ||
        !Readable(context + 0x34, sizeof(void*))) return false;
    void* manager = *reinterpret_cast<void**>(context + 0x34);
    if (!Readable(manager, 0x3C)) return false;
    using WaitFor = uint32_t (__thiscall*)(void*, uint32_t);
    auto wait = reinterpret_cast<WaitFor>(engine + kWaitForRva);
    ++sort_wait_calls;
    return wait(manager, ticket) != UINT32_MAX;
}

uint32_t RunDraws(const GatherKey* keys, const uint32_t* order, uint32_t count) {
    uint32_t draws = 0;
    uint32_t run = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const bool split = i == 0 || !SameGatherKey(keys[order[i]], keys[order[i - 1]]);
        if (split && run) draws += EstimateGatherRunDraws(run, keys[order[i - 1]].group_cap);
        if (split) run = 0;
        ++run;
    }
    if (run) draws += EstimateGatherRunDraws(run, keys[order[count - 1]].group_cap);
    return draws;
}

bool Prepare(ListHead* list) {
    LARGE_INTEGER start{};
    static const LONGLONG frequency = [] {
        LARGE_INTEGER value{};
        return QueryPerformanceFrequency(&value) ? value.QuadPart : 0;
    }();
    QueryPerformanceCounter(&start);
    auto finish = [&](bool applied) {
        LARGE_INTEGER end{};
        QueryPerformanceCounter(&end);
        if (frequency > 0) {
            const uint64_t us = static_cast<uint64_t>((end.QuadPart - start.QuadPart) * 1000000 / frequency);
            gather_us += us;
        }
        if (applied) {
            PublishTelemetry(installed.load() != 0);
        } else {
            const uint32_t count = fallback_calls.fetch_add(1) + 1;
            if (PublishOpaqueFallback(count)) PublishTelemetry(installed.load() != 0);
        }
        return applied;
    };
    auto reject = [&](std::atomic<uint64_t>& counter) {
        ++counter;
        return finish(false);
    };
    if (!list || !Readable(list, sizeof(ListHead))) {
        ++reject_list;
        return reject(reject_input);
    }
    if (opaque_depth != 1 || swapped_list) {
        ++reject_reentrant;
        return reject(reject_input);
    }
    const uint32_t count = list->count;
    if (count < 2 || count > kMaxRecords) {
        ++reject_count;
        return reject(reject_input);
    }
    auto device_allowed = [&]() {
        uint32_t rejected_mask = 0;
        bool state_observed = false;
        if (DeviceStateAllowsReorder(rejected_mask, state_observed)) return true;
        if (state_observed) ++reject_state_masks[rejected_mask];
        else ++reject_state_unavailable;
        return false;
    };
    if (!kPass7OrderContractVerified) {
        const uint64_t rejected_before = reject_order_contract.fetch_add(1, std::memory_order_relaxed);
        if (SampleOpaqueDeviceState(rejected_before)) {
            ++device_state_samples;
            if (!device_allowed()) ++reject_device_state;
        }
        return finish(false);
    }
    if (!device_allowed()) return reject(reject_device_state);
    if (!WaitForNativeSort(list->sort_ticket)) return reject(reject_sort_wait);
    if (!device_allowed()) return reject(reject_device_state);
    Record* records = list->records;
    if (!Readable(records, count * sizeof(Record))) {
        ++reject_record_range;
        return reject(reject_input);
    }
    if (count >= kParallelThreshold) ++parallel_candidate_lists;
    const bool capture_records = count >= kParallelThreshold && render_scheduler &&
        TKOM_GetWorkerCount(render_scheduler) >= 2;
    uint64_t hash = 14695981039346656037ull;
    for (uint32_t i = 0; i < count; ++i) {
        const Record record = records[i];
        uint32_t flags = 0;
        if (!ReadFlags(record.context, flags)) return reject(reject_context);
        if (capture_records) snapshot_records[i] = record;
        gathered_keys[i].key = record.key;
        gathered_keys[i].flags = flags;
        const auto eligibility = ReadMaterialEligibility(record.key, gathered_keys[i]);
        if (eligibility != MaterialEligibility::eligible) {
            if (eligibility == MaterialEligibility::unreadable) ++reject_material_unreadable;
            else if (eligibility == MaterialEligibility::noninstanced) ++reject_material_noninstanced;
            else ++reject_material_unverified;
            return finish(false);
        }
        hash ^= record.key;
        hash *= 1099511628211ull;
        hash ^= flags;
        hash *= 1099511628211ull;
        hash ^= gathered_keys[i].material;
        hash *= 1099511628211ull;
        hash ^= gathered_keys[i].renderer;
        hash *= 1099511628211ull;
        hash ^= gathered_keys[i].group_cap;
        hash *= 1099511628211ull;
    }
    const GatherCacheDecision cached = gather_cache.Find(list, gathered_keys, count, hash);
    if (cached == GatherCacheDecision::no_reorder) {
        ++cache_no_reorder_hits;
        return reject(reject_no_reorder);
    }
    if (cached == GatherCacheDecision::no_draw_savings) {
        ++cache_no_savings_hits;
        return reject(reject_no_draw_savings);
    }
    bool records_ready = false;
    uint32_t before = 0;
    uint32_t after = 0;
    uint32_t moved = 0;
    if (cached == GatherCacheDecision::reordered) {
        ++cache_reordered_hits;
        std::memcpy(gathered_order, gather_cache.Order(), count * sizeof(uint32_t));
        before = gather_cache.Before();
        after = gather_cache.After();
        moved = gather_cache.Moved();
    } else {
        uint32_t avoided_splits = 0;
        const TKOM_Result result = capture_records ?
            PrepareGatherRecordsAdaptive(render_scheduler, gathered_keys, snapshot_records, count,
                gathered_order, gathered_records, &avoided_splits, &records_ready) :
            GatherCompatibleOrderAdaptive(render_scheduler, gathered_keys, count, gathered_order, &avoided_splits);
        if (result != TKOM_OK)
            return reject(reject_adaptive);
        if (avoided_splits == 0) {
            gather_cache.Store(list, gathered_keys, count, hash,
                GatherCacheDecision::no_reorder, nullptr, 0, 0, 0);
            return reject(reject_no_reorder);
        }
        uint32_t run = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const bool split = i == 0 || !SameGatherKey(gathered_keys[i], gathered_keys[i - 1]);
            if (split && run) before += EstimateGatherRunDraws(run, gathered_keys[i - 1].group_cap);
            if (split) run = 0;
            ++run;
            if (gathered_order[i] != i) ++moved;
        }
        if (run) before += EstimateGatherRunDraws(run, gathered_keys[count - 1].group_cap);
        after = RunDraws(gathered_keys, gathered_order, count);
        if (after >= before) {
            gather_cache.Store(list, gathered_keys, count, hash,
                GatherCacheDecision::no_draw_savings, nullptr, 0, 0, 0);
            return reject(reject_no_draw_savings);
        }
        gather_cache.Store(list, gathered_keys, count, hash,
            GatherCacheDecision::reordered, gathered_order, before, after, moved);
    }
    if (!records_ready) {
        const Record* source = capture_records ? snapshot_records : records;
        for (uint32_t i = 0; i < count; ++i)
            gathered_records[i] = source[gathered_order[i]];
    }
    if (!device_allowed()) return reject(reject_device_state);
    saved_records = records;
    swapped_list = list;
    swapped_count = count;
    swapped_prepared_by_workers = records_ready;
    list->records = gathered_records;
    ++gathered_calls;
    original_batches += before;
    gathered_batches += after;
    instances_moved += moved;
    if (before > after) draws_avoided += before - after;
    return finish(true);
}

void Restore() {
    if (swapped_list) {
        render_consumed_records += swapped_count;
        if (swapped_prepared_by_workers) worker_prepared_consumed += swapped_count;
        swapped_list->records = saved_records;
        swapped_list = nullptr;
        saved_records = nullptr;
        swapped_count = 0;
        swapped_prepared_by_workers = false;
        PublishTelemetry(installed.load() != 0);
    }
    if (opaque_depth != 0) InterlockedDecrement(&opaque_depth);
}

extern "C" int __cdecl OpaqueGatherTry(void* list) {
    return Prepare(static_cast<ListHead*>(list)) ? 1 : 0;
}

void __cdecl OpaqueGatherRestore() {
    Restore();
}

void __declspec(naked) OpaqueGatherEntry() {
    __asm {
        cmp dword ptr [esp + 4], 7
        jne original_entry
        lock inc dword ptr opaque_depth
        push ecx
        push dword ptr [esp + 12]
        call OpaqueGatherTry
        add esp, 4
        pop ecx
        test eax, eax
        jz original_after_failed_prepare
        mov eax, dword ptr [esp]
        mov opaque_saved_return, eax
        mov dword ptr [esp], offset OpaqueGatherAfter
        jmp dword ptr opaque_trampoline
    original_after_failed_prepare:
        lock dec dword ptr opaque_depth
    original_entry:
        jmp dword ptr opaque_trampoline
    }
}

void __declspec(naked) OpaqueGatherAfter() {
    __asm {
        push eax
        call OpaqueGatherRestore
        pop eax
        jmp dword ptr opaque_saved_return
    }
}

bool WritePatch(uint8_t* module, const uint8_t* bytes) {
    DWORD old = 0;
    if (!VirtualProtect(module + kBuilderRva, kPatch, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(module + kBuilderRva, bytes, kPatch);
    DWORD ignored = 0;
    VirtualProtect(module + kBuilderRva, kPatch, old, &ignored);
    return FlushInstructionCache(GetCurrentProcess(), module + kBuilderRva, kPatch) != FALSE;
}

} // namespace

static TKOM_Result GatherAdaptive(TKOM_Scheduler* scheduler, const GatherKey* keys,
    const GatherRecord* snapshot, uint32_t count, uint32_t* order, GatherRecord* records_output,
    uint32_t* avoided_splits, bool* records_ready) {
    if (!keys || !order || !avoided_splits || count > kMaxRecords)
        return TKOM_ERROR_INVALID_ARGUMENT;
    *avoided_splits = 0;
    if (records_ready) *records_ready = false;
    uint32_t workers = scheduler ? TKOM_GetWorkerCount(scheduler) : 0;
    if (count < kParallelThreshold || workers < 2) {
        *avoided_splits = GatherCompatibleOrder(keys, count, order);
        return TKOM_OK;
    }
    if (graph_scheduler && graph_scheduler != scheduler) {
        *avoided_splits = GatherCompatibleOrder(keys, count, order);
        return TKOM_OK;
    }

    workers = (count / 256u < workers) ? count / 256u : workers;
    if (workers > kGatherWorkers) workers = kGatherWorkers;
    if (workers < 2) {
        *avoided_splits = GatherCompatibleOrder(keys, count, order);
        return TKOM_OK;
    }

    if (!RunGatherTasks(scheduler, keys, count, workers, false, order, snapshot, records_output)) {
        *avoided_splits = GatherCompatibleOrder(keys, count, order);
        return TKOM_OK;
    }
    std::memset(group_slots, 0, sizeof(group_slots));
    std::memset(group_counts, 0, count * sizeof(uint32_t));
    std::memset(chunk_offsets, 0, sizeof(chunk_offsets));
    active_group_count = 0;
    uint32_t adjacent_splits = 0;
    for (uint32_t chunk = 0; chunk < workers; ++chunk) {
        adjacent_splits += chunk_adjacent_splits[chunk];
        for (uint32_t local = 0; local < chunk_unique_counts[chunk]; ++local) {
            const GatherKey& key = chunk_group_keys[chunk][local];
            uint32_t slot = HashGatherKey(key) & (kHashSlots - 1u);
            while (group_slots[slot].used && !SameGatherKey(group_slots[slot].key, key))
                slot = (slot + 1u) & (kHashSlots - 1u);
            if (!group_slots[slot].used) {
                group_slots[slot].used = 1;
                group_slots[slot].key = key;
                group_slots[slot].group = active_group_count++;
            }
            const uint32_t group = group_slots[slot].group;
            const uint32_t local_count = chunk_group_counts[chunk][local];
            chunk_group_to_global[chunk][local] = group;
            chunk_offsets[chunk][group] = local_count;
            group_counts[group] += local_count;
        }
    }

    if (adjacent_splits + 1u == active_group_count) {
        for (uint32_t i = 0; i < count; ++i) order[i] = i;
        return TKOM_OK;
    }

    uint32_t total = 0;
    for (uint32_t group = 0; group < active_group_count; ++group) {
        group_bases[group] = total;
        total += group_counts[group];
        uint32_t offset = group_bases[group];
        for (uint32_t chunk = 0; chunk < workers; ++chunk) {
            const uint32_t chunk_count = chunk_offsets[chunk][group];
            chunk_offsets[chunk][group] = offset;
            offset += chunk_count;
        }
    }
    if (total != count || !RunGatherTasks(scheduler, keys, count, workers, true, order, snapshot, records_output)) {
        *avoided_splits = GatherCompatibleOrder(keys, count, order);
        return TKOM_OK;
    }

    const uint32_t gathered_splits = active_group_count - 1;
    *avoided_splits = adjacent_splits > gathered_splits ? adjacent_splits - gathered_splits : 0;
    if (records_ready && snapshot) *records_ready = true;
    return TKOM_OK;
}

TKOM_Result GatherCompatibleOrderAdaptive(TKOM_Scheduler* scheduler, const GatherKey* keys,
    uint32_t count, uint32_t* order, uint32_t* avoided_splits) {
    return GatherAdaptive(scheduler, keys, nullptr, count, order, nullptr, avoided_splits, nullptr);
}

TKOM_Result PrepareGatherRecordsAdaptive(TKOM_Scheduler* scheduler, const GatherKey* keys,
    const GatherRecord* snapshot, uint32_t count, uint32_t* order, GatherRecord* output,
    uint32_t* avoided_splits, bool* records_ready) {
    if (!records_ready || !avoided_splits || !ValidRecordBuffers(keys, snapshot, count, order, output))
        return TKOM_ERROR_INVALID_ARGUMENT;
    return GatherAdaptive(scheduler, keys, snapshot, count, order, output, avoided_splits, records_ready);
}

TKOM_Result ReleaseGatherWorkerGraphs(TKOM_Scheduler* scheduler) {
    if (!scheduler) return TKOM_ERROR_INVALID_ARGUMENT;
    return DestroyGatherGraphs(scheduler);
}

TKOM_Result SetOpaqueBatchGather(void* verified_module, bool enabled) {
    // The existing detour cannot yet guarantee safe concurrent install and recovery.
    if (enabled) return TKOM_ERROR_NOT_SUPPORTED;
    auto* module = static_cast<uint8_t*>(verified_module);
    if (!module) return TKOM_ERROR_INCOMPATIBLE_HOST;
    if (!enabled) {
        installed.store(0);
        for (int i = 0; i < 1000 && opaque_depth != 0; ++i) Sleep(1);
        if (opaque_depth != 0) return TKOM_ERROR_BUSY;
        if (engine && std::memcmp(engine + kBuilderRva, original, kPatch) != 0) {
            if (!WritePatch(engine, original)) return TKOM_ERROR_INTERNAL;
        }
        engine = nullptr;
        gather_cache.Clear();
        const TKOM_Result result = DestroyGatherScheduler();
        DestroyTelemetryMapping();
        return result;
    }
    if (installed.load() && engine == module) return TKOM_OK;
    if (!ModuleMatches(module)) return TKOM_ERROR_INCOMPATIBLE_HOST;
    if (!opaque_trampoline && !BuildTrampoline(module)) return TKOM_ERROR_OUT_OF_MEMORY;
    if (!CreateTelemetryMapping()) return TKOM_ERROR_OUT_OF_MEMORY;
    std::memcpy(original, kPrologue, kPatch);
    uint8_t replacement[kPatch] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90};
    const uint32_t displacement = reinterpret_cast<uint32_t>(&OpaqueGatherEntry) -
        (reinterpret_cast<uint32_t>(module + kBuilderRva) + 5);
    std::memcpy(replacement + 1, &displacement, sizeof(displacement));
    CreateGatherScheduler();
    TKOM_Result patch_result = TKOM_OK;
    {
        SuspendedThreads threads;
        if (!threads.SuspendAllExceptCurrent(reinterpret_cast<uintptr_t>(module + kBuilderRva))) {
            patch_result = TKOM_ERROR_BUSY;
        } else if (!ModuleMatches(module) || !WritePatch(module, replacement)) {
            patch_result = TKOM_ERROR_INTERNAL;
        } else {
            engine = module;
            installed.store(1);
        }
    }
    if (patch_result != TKOM_OK) {
        const TKOM_Result cleanup_result = DestroyGatherScheduler();
        DestroyTelemetryMapping();
        return cleanup_result == TKOM_OK ? patch_result : cleanup_result;
    }
    return TKOM_OK;
}

TKOM_Result ReadOpaqueBatchGather(void* verified_module, uint32_t& enabled, uint32_t& gathered, uint32_t& fallbacks) {
    auto* module = static_cast<uint8_t*>(verified_module);
    enabled = module && installed.load() && engine == module;
    gathered = gathered_calls.load();
    fallbacks = fallback_calls.load();
    return module ? TKOM_OK : TKOM_ERROR_INCOMPATIBLE_HOST;
}

TKOM_Result ReadOpaqueGatherStats(uint32_t group, uint32_t& a, uint32_t& b, uint32_t& c) {
    auto clamp = [](uint64_t value) {
        return value > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<uint32_t>(value);
    };
    if (group == 0) {
        a = clamp(original_batches.load());
        b = clamp(gathered_batches.load());
        c = clamp(instances_moved.load());
        return TKOM_OK;
    }
    if (group == 1) {
        a = clamp(draws_avoided.load());
        b = clamp(gather_us.load());
        c = 0;
        return TKOM_OK;
    }
    return TKOM_ERROR_INVALID_ARGUMENT;
}

} // namespace tkom::render
#else
namespace tkom::render {
TKOM_Result GatherCompatibleOrderAdaptive(TKOM_Scheduler*, const GatherKey* keys,
    uint32_t count, uint32_t* order, uint32_t* avoided_splits) {
    if (!keys || !order || !avoided_splits || count > 4096)
        return TKOM_ERROR_INVALID_ARGUMENT;
    *avoided_splits = GatherCompatibleOrder(keys, count, order);
    return TKOM_OK;
}
TKOM_Result PrepareGatherRecordsAdaptive(TKOM_Scheduler*, const GatherKey* keys,
    const GatherRecord* snapshot, uint32_t count, uint32_t* order, GatherRecord* output,
    uint32_t* avoided_splits, bool* records_ready) {
    if (!records_ready || !avoided_splits || !ValidRecordBuffers(keys, snapshot, count, order, output))
        return TKOM_ERROR_INVALID_ARGUMENT;
    *records_ready = false;
    *avoided_splits = GatherCompatibleOrder(keys, count, order);
    return TKOM_OK;
}
TKOM_Result ReleaseGatherWorkerGraphs(TKOM_Scheduler*) { return TKOM_OK; }
TKOM_Result SetOpaqueBatchGather(void*, bool) { return TKOM_ERROR_NOT_SUPPORTED; }
TKOM_Result ReadOpaqueBatchGather(void*, uint32_t& enabled, uint32_t& gathered, uint32_t& fallbacks) {
    enabled = gathered = fallbacks = 0;
    return TKOM_ERROR_NOT_SUPPORTED;
}
TKOM_Result ReadOpaqueGatherStats(uint32_t, uint32_t& a, uint32_t& b, uint32_t& c) {
    a = b = c = 0;
    return TKOM_ERROR_NOT_SUPPORTED;
}
} // namespace tkom::render
#endif
