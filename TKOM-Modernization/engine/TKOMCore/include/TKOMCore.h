#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef TKOMCORE_BUILD
#  define TKOM_API __declspec(dllexport)
#else
#  define TKOM_API __declspec(dllimport)
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TKOM_Scheduler TKOM_Scheduler;
typedef struct TKOM_TaskGraph TKOM_TaskGraph;
typedef struct TKOM_GameProfile TKOM_GameProfile;
typedef struct TKOM_BulletConstraintBatchPlan TKOM_BulletConstraintBatchPlan;
typedef struct TKOM_BulletIslandPlan TKOM_BulletIslandPlan;
typedef struct TKOM_EnforceControlResult {
    uint32_t instruction_offset;
    uint32_t instructions_executed;
    uint32_t stopped_on_unsupported_opcode;
} TKOM_EnforceControlResult;
typedef void (__cdecl *TKOM_TaskFunction)(void* context);
typedef void (__cdecl *TKOM_LogFunction)(int level, const char* message, void* context);
typedef void (__cdecl *TKOM_BulletConstraintBatchFunction)(void* context,
    const uint32_t* constraint_indices, uint32_t count);
typedef void (__cdecl *TKOM_BulletIslandFunction)(void* context, uint32_t island_index,
    const uint32_t* constraint_indices, uint32_t count);
/* ABI-neutral equivalents of Bullet's btIParallelForBody/btIParallelSumBody.
   A callback owns only [begin,end); it must not touch engine objects directly.
   The caller captures immutable data and commits results on the owner thread. */
typedef void (__cdecl *TKOM_BulletParallelForFunction)(void* context,
    uint32_t begin, uint32_t end);
typedef float (__cdecl *TKOM_BulletParallelSumFunction)(void* context,
    uint32_t begin, uint32_t end);

enum TKOM_Result {
    TKOM_OK = 0,
    TKOM_ERROR_INVALID_ARGUMENT = 1,
    TKOM_ERROR_OUT_OF_MEMORY = 2,
    TKOM_ERROR_NOT_SUPPORTED = 3,
    TKOM_ERROR_INCOMPATIBLE_HOST = 4,
    TKOM_ERROR_TIMEOUT = 5,
    TKOM_ERROR_BUSY = 6,
    TKOM_ERROR_INTERNAL = 7
};

enum TKOM_TaskPriority {
    TKOM_PRIORITY_LOW = 0,
    TKOM_PRIORITY_NORMAL = 1,
    TKOM_PRIORITY_HIGH = 2
};

enum TKOM_SchedulerFlags {
    TKOM_SCHEDULER_SEQUENTIAL = 1u,
    TKOM_SCHEDULER_ALLOW_SEQUENTIAL_FALLBACK = 2u,
    /* Batch computations run entirely on pool workers. The synchronous APIs
       still wait on the calling thread. Incompatible with sequential flags. */
    TKOM_SCHEDULER_WORKER_ONLY_BATCHES = 4u
};

enum TKOM_WorkerFamily {
    TKOM_WORKER_SHARED = 0,
    TKOM_WORKER_SORT = 1,
    TKOM_WORKER_PHYSICS = 2,
    TKOM_WORKER_RENDER = 3,
    TKOM_WORKER_SIMULATION = 4,
    TKOM_WORKER_SCRIPTING = 5
};

enum TKOM_GameVariant {
    TKOM_GAME_UNKNOWN = 0,
    TKOM_GAME_PRODUCTION_1 = 1,
    TKOM_GAME_DEVELOPMENT_1 = 2
};

enum TKOM_RemoteCommand {
    TKOM_REMOTE_QUERY_DBVT = 1,
    TKOM_REMOTE_SET_DBVT = 2,
    TKOM_REMOTE_QUERY_VM_ADD_BATCH = 3,
    TKOM_REMOTE_SET_VM_ADD_BATCH = 4,
    TKOM_REMOTE_VM_ADD_BATCH_COUNT = 5,
    TKOM_REMOTE_QUERY_PIPELINE_SORT = 6,
    TKOM_REMOTE_SET_PIPELINE_SORT = 7,
    TKOM_REMOTE_PIPELINE_SORT_STATS = 8,
    TKOM_REMOTE_PIPELINE_SORT_ROUTING = 9,
    TKOM_REMOTE_PIPELINE_SORT_POLICY = 10,
    TKOM_REMOTE_PIPELINE_SORT_HANDOFF = 11,
    TKOM_REMOTE_PIPELINE_SORT_TIMING = 12,
    TKOM_REMOTE_PIPELINE_SORT_ECONOMICS = 13,
    TKOM_REMOTE_PIPELINE_SORT_REASONS = 14,
    TKOM_REMOTE_SET_BULLET_MAINTENANCE = 15,
    TKOM_REMOTE_QUERY_BULLET_MAINTENANCE = 16,
    TKOM_REMOTE_SET_INSTANCE_PACKING = 17,
    TKOM_REMOTE_QUERY_INSTANCE_PACKING = 18,
    TKOM_REMOTE_SET_OPAQUE_GATHER = 19,
    TKOM_REMOTE_QUERY_OPAQUE_GATHER = 20,
    TKOM_REMOTE_OPAQUE_GATHER_STATS = 21,
    TKOM_REMOTE_BULLET_REASONS = 22,
    TKOM_REMOTE_SET_BULLET_TRANSFORM = 23,
    TKOM_REMOTE_QUERY_BULLET_TRANSFORM = 24,
    TKOM_REMOTE_SET_BULLET_SOLVER_BOUNDARY = 25,
    TKOM_REMOTE_QUERY_BULLET_SOLVER_BOUNDARY = 26,
    TKOM_REMOTE_BULLET_SOLVER_STATS = 27,
    TKOM_REMOTE_SET_ENTITY_MATRIX_CACHE = 28,
    TKOM_REMOTE_QUERY_ENTITY_MATRIX_CACHE = 29,
    TKOM_REMOTE_ENTITY_MATRIX_CACHE_STATS = 30,
    TKOM_REMOTE_ENTITY_TRANSFORM_CHAIN_STATS = 31
};

/* Read groups of three cumulative counters with TKOM_REMOTE_PIPELINE_SORT_REASONS.
   The command's input value selects the group (zero-based). */
enum TKOM_SortDecision {
    TKOM_SORT_EMPTY = 0,
    TKOM_SORT_SMALL,
    TKOM_SORT_BELOW_COST,
    TKOM_SORT_UNPROFITABLE,
    TKOM_SORT_LANES_FULL,
    TKOM_SORT_NATIVE_BARRIER,
    TKOM_SORT_RANGE_OVERLAP,
    TKOM_SORT_PROXY_POOL_FULL,
    TKOM_SORT_SCHEDULER_REFUSED,
    TKOM_SORT_NATIVE_SAMPLE,
    TKOM_SORT_INVALID_RANGE,
    TKOM_SORT_OTHER_MANAGER,
    TKOM_SORT_DECISION_COUNT
};

typedef struct TKOM_RemoteRequest {
    uint32_t magic;
    uint32_t command;
    uint32_t value;
    uint32_t result;
    uint32_t detail;
    uint32_t extra;
} TKOM_RemoteRequest;

#define TKOM_REMOTE_REQUEST_MAGIC 0x544B4F4Du

typedef struct TKOM_SchedulerConfig {
    uint32_t struct_size;
    uint32_t worker_count; /* 0 selects a topology-based default. */
    uint32_t flags;
    uint32_t reserved;
    TKOM_LogFunction log_function;
    void* log_context;
} TKOM_SchedulerConfig;

typedef struct TKOM_TaskDesc {
    TKOM_TaskFunction function;
    void* context; /* Must remain valid until the graph finishes. */
    uint32_t priority;
    uint32_t reserved;
} TKOM_TaskDesc;

typedef struct TKOM_TaskDependency {
    uint32_t prerequisite;
    uint32_t dependent;
} TKOM_TaskDependency;

typedef struct TKOM_TaskGraphStats {
    uint32_t struct_size;
    uint32_t task_count;
    uint32_t completed_count;
    uint32_t failed_count;
    uint32_t reserved[4];
} TKOM_TaskGraphStats;

typedef struct TKOM_CpuTopology {
    uint32_t struct_size;
    uint32_t logical_processors;
    uint32_t physical_cores;
    uint32_t recommended_workers;
} TKOM_CpuTopology;

typedef struct TKOM_GameProfileInfo {
    uint32_t struct_size;
    uint32_t variant;
    char executable_sha256[65];
    char engine_sha256[65];
} TKOM_GameProfileInfo;

TKOM_API const char* __cdecl TKOM_GetVersion(void);
TKOM_API TKOM_Result __cdecl TKOM_GetCpuTopology(TKOM_CpuTopology* topology);
TKOM_API TKOM_Result __cdecl TKOM_LogMessage(TKOM_Scheduler* scheduler, int level, const char* message);

TKOM_API TKOM_Result __cdecl TKOM_CreateScheduler(const TKOM_SchedulerConfig* config, TKOM_Scheduler** scheduler);
TKOM_API TKOM_Result __cdecl TKOM_CreateSchedulerForFamily(const TKOM_SchedulerConfig* config,
    uint32_t worker_family, TKOM_Scheduler** scheduler);
TKOM_API TKOM_Result __cdecl TKOM_SubmitGraph(
    TKOM_Scheduler* scheduler,
    const TKOM_TaskDesc* tasks,
    uint32_t task_count,
    const TKOM_TaskDependency* dependencies,
    uint32_t dependency_count,
    TKOM_TaskGraph** graph);
/* Pass a null slot initially. After TKOM_WaitGraph completes, the same slot
   can be submitted again by its owner. Destroy it with TKOM_DestroyGraph. */
TKOM_API TKOM_Result __cdecl TKOM_SubmitReusableTask(
    TKOM_Scheduler* scheduler, const TKOM_TaskDesc* task, TKOM_TaskGraph** slot);
TKOM_API TKOM_Result __cdecl TKOM_WaitGraph(TKOM_TaskGraph* graph, uint32_t timeout_ms);
TKOM_API TKOM_Result __cdecl TKOM_GetGraphStats(const TKOM_TaskGraph* graph, TKOM_TaskGraphStats* stats);
TKOM_API TKOM_Result __cdecl TKOM_DestroyGraph(TKOM_TaskGraph* graph);
TKOM_API TKOM_Result __cdecl TKOM_WaitIdle(TKOM_Scheduler* scheduler, uint32_t timeout_ms);
TKOM_API uint32_t __cdecl TKOM_GetWorkerCount(const TKOM_Scheduler* scheduler);
/* Grows a live pool; shrinking is intentionally unsupported in this initial ABI. */
TKOM_API TKOM_Result __cdecl TKOM_SetWorkerCount(TKOM_Scheduler* scheduler, uint32_t worker_count);
TKOM_API TKOM_Result __cdecl TKOM_DestroyScheduler(TKOM_Scheduler* scheduler);

TKOM_API void* __cdecl TKOM_Allocate(size_t size, size_t alignment);
TKOM_API void __cdecl TKOM_Free(void* memory);

/* Reconstructed Enforce/Bullet x86 data conversions. Buffers use Bullet's 16-byte
   btTransform layout (64 bytes) and Enforce's Matrix43 layout (48 bytes). */
TKOM_API TKOM_Result __cdecl TKOM_BulletTransformToMatrix43(const float* transform16, float* matrix43_12);
TKOM_API TKOM_Result __cdecl TKOM_BulletTransformOffsetToMatrix43(const float* transform16,
    const float* offset3, float* matrix43_12);
TKOM_API TKOM_Result __cdecl TKOM_BulletMatrix43ToTransform(const float* matrix43_12, float* transform16);

/* Synchronous batches over caller-owned snapshots. Inputs must remain immutable
   and outputs exclusive for the entire call. Input and output spans may not
   overlap. Pass a null scheduler to use the serial path. */
TKOM_API TKOM_Result __cdecl TKOM_BulletTransformsToMatrix43Batch(
    TKOM_Scheduler* scheduler, const float* transforms16, float* matrices43_12, uint32_t count);
TKOM_API TKOM_Result __cdecl TKOM_BulletMatrices43ToTransformsBatch(
    TKOM_Scheduler* scheduler, const float* matrices43_12, float* transforms16, uint32_t count);

/* Capture/compute/commit primitive for World::UpdateEntities.  The engine
   owns the snapshots; TKOMCore never dereferences an Enforce Entity pointer.
   Each Matrix43 is three row-major rows of four floats (48 bytes).  The
   worker computes parent * local into an exclusive output span.  A null
   parent span means that the local snapshot is already in world space.
   Optional generation arrays let the owner skip unchanged entities without
   allocating a per-frame dirty list.  The caller commits the resulting
   matrices to Enforce after this synchronous call returns. */
TKOM_API TKOM_Result __cdecl TKOM_UpdateEntityTransformsBatch(
    TKOM_Scheduler* scheduler, const float* local_matrices43,
    const float* parent_matrices43, uint32_t count, float* world_matrices43,
    const uint32_t* input_generations, uint32_t* committed_generations);

/* Bullet-MT compatible constraint batching. Capture body endpoints on the
   owner thread, build deterministic conflict-free phases, then execute each
   phase in parallel. A body may not be written by two constraints in one
   phase; phase order remains observable and deterministic. */
TKOM_API TKOM_Result __cdecl TKOM_BulletBuildConstraintBatches(
    const uint32_t* body_a, const uint32_t* body_b, uint32_t constraint_count,
    TKOM_BulletConstraintBatchPlan** plan);
TKOM_API TKOM_Result __cdecl TKOM_BulletRunConstraintBatches(
    TKOM_Scheduler* scheduler, const TKOM_BulletConstraintBatchPlan* plan,
    TKOM_BulletConstraintBatchFunction function, void* context);
TKOM_API uint32_t __cdecl TKOM_BulletConstraintBatchCount(
    const TKOM_BulletConstraintBatchPlan* plan);
TKOM_API void __cdecl TKOM_DestroyBulletConstraintBatches(
    TKOM_BulletConstraintBatchPlan* plan);

/* btSimulationIslandManagerMt-compatible capture/dispatch. Constraints that
   share a body endpoint are placed in one connected island. Island order and
   constraint order are stable, and the callback is the sole owner of the
   captured island result; no Enforce object is accessed by TKOMCore. */
TKOM_API TKOM_Result __cdecl TKOM_BulletBuildIslandPlan(
    const uint32_t* body_a, const uint32_t* body_b, uint32_t constraint_count,
    TKOM_BulletIslandPlan** plan);
TKOM_API TKOM_Result __cdecl TKOM_BulletRunIslands(
    TKOM_Scheduler* scheduler, const TKOM_BulletIslandPlan* plan,
    TKOM_BulletIslandFunction function, void* context);
TKOM_API uint32_t __cdecl TKOM_BulletIslandCount(const TKOM_BulletIslandPlan* plan);
TKOM_API void __cdecl TKOM_DestroyBulletIslandPlan(TKOM_BulletIslandPlan* plan);

/* Bullet btITaskScheduler-compatible range primitives. They are synchronous
   at this ABI boundary, but compute ranges on TKOMCore workers when profitable.
   The serial path is selected for null/sequential schedulers or a range too
   small to expose useful worker parallelism. A submission error is returned;
   the adapter never silently reruns a partially completed range. */
TKOM_API TKOM_Result __cdecl TKOM_BulletParallelFor(
    TKOM_Scheduler* scheduler, uint32_t begin, uint32_t end, uint32_t grain_size,
    TKOM_BulletParallelForFunction function, void* context);
TKOM_API TKOM_Result __cdecl TKOM_BulletParallelSum(
    TKOM_Scheduler* scheduler, uint32_t begin, uint32_t end, uint32_t grain_size,
    TKOM_BulletParallelSumFunction function, void* context, float* result);

typedef struct TKOM_Aabb {
    float min[3];
    float max[3];
} TKOM_Aabb;
typedef struct TKOM_AabbSnapshot TKOM_AabbSnapshot;
typedef struct TKOM_AabbQueryBatch TKOM_AabbQueryBatch;

/* Counts inclusive overlaps per query in input order. This does not mutate or
   traverse native Bullet storage, dispatch callbacks or construct contact pairs. */
TKOM_API TKOM_Result __cdecl TKOM_CountAabbOverlapsBatch(TKOM_Scheduler* scheduler,
    const TKOM_Aabb* boxes, uint32_t box_count, const TKOM_Aabb* queries, uint32_t query_count,
    uint32_t* overlap_counts);

/* Builds an immutable index over finite, ordered AABBs and owns its copy.
   Concurrent queries may share a snapshot. Destroy after all queries finish. */
TKOM_API TKOM_Result __cdecl TKOM_CreateAabbSnapshot(const TKOM_Aabb* boxes, uint32_t box_count,
    TKOM_AabbSnapshot** snapshot);
TKOM_API TKOM_Result __cdecl TKOM_QueryAabbSnapshot(TKOM_Scheduler* scheduler,
    const TKOM_AabbSnapshot* snapshot, const TKOM_Aabb* queries, uint32_t query_count,
    uint32_t* overlap_counts);
TKOM_API void __cdecl TKOM_DestroyAabbSnapshot(TKOM_AabbSnapshot* snapshot);

/* Worker-only submission. Requires a threaded scheduler. The snapshot, queries
   and exclusive output must remain valid until completion. The caller does no
   query work. Read outputs only after a successful wait. */
TKOM_API TKOM_Result __cdecl TKOM_SubmitAabbSnapshotQueries(TKOM_Scheduler* scheduler,
    const TKOM_AabbSnapshot* snapshot, const TKOM_Aabb* queries, uint32_t query_count,
    uint32_t* overlap_counts, TKOM_AabbQueryBatch** batch);
TKOM_API TKOM_Result __cdecl TKOM_WaitAabbQueryBatch(TKOM_AabbQueryBatch* batch, uint32_t timeout_ms);
/* Returns TKOM_ERROR_BUSY while work is outstanding. */
TKOM_API TKOM_Result __cdecl TKOM_DestroyAabbQueryBatch(TKOM_AabbQueryBatch* batch);

/* Enforce retail opcode 14 branch operation. The target is based on the
   instruction pointer and a signed 16-bit displacement measured in dwords. */
TKOM_API TKOM_Result __cdecl TKOM_EnforceBranchIfFlagClear(
    uint8_t flags, const void* instruction_pointer, int16_t displacement, void** target, uint32_t* taken);
/* Executes retail control-flow opcodes 2 and 9-14 until another opcode,
   an invalid branch target, or the instruction budget is reached. */
TKOM_API TKOM_Result __cdecl TKOM_EnforceRunControlFlow(
    const uint8_t* bytecode, uint32_t bytecode_size, uint32_t instruction_offset,
    uint8_t comparison_flags, uint32_t instruction_budget, TKOM_EnforceControlResult* result);

typedef struct TKOM_EnforceControlRequest {
    const uint8_t* bytecode;
    uint32_t bytecode_size;
    uint32_t instruction_offset;
    uint32_t instruction_budget;
    uint8_t comparison_flags;
} TKOM_EnforceControlRequest;

typedef struct TKOM_EnforceControlBatchResult {
    TKOM_EnforceControlResult control;
    uint32_t status;
} TKOM_EnforceControlBatchResult;

/* Read-only bytecode snapshots may be shared. Results are owned by the caller
   and written in request order. Each result includes the scalar routine status. */
TKOM_API TKOM_Result __cdecl TKOM_EnforceRunControlFlowBatch(TKOM_Scheduler* scheduler,
    const TKOM_EnforceControlRequest* requests, TKOM_EnforceControlBatchResult* results, uint32_t count);

/* Exact SHA-256 profiles for the inspected retail/dev installation only. */
/* variant may be UNKNOWN for process-based selection, or an exact variant enum. */
TKOM_API TKOM_Result __cdecl TKOM_OpenGameProfile(const wchar_t* game_directory, uint32_t variant, TKOM_GameProfile** profile);
TKOM_API TKOM_Result __cdecl TKOM_GetGameProfileInfo(const TKOM_GameProfile* profile, TKOM_GameProfileInfo* info);
/* Resolves an export by name only from an already-loaded, matching Enforce DLL. Never loads or calls it. */
TKOM_API TKOM_Result __cdecl TKOM_ResolveValidatedExport(
    const TKOM_GameProfile* profile, const char* symbol_name, void** address);
TKOM_API void __cdecl TKOM_CloseGameProfile(TKOM_GameProfile* profile);

/* Experimental, reversible retail-only throttling of Bullet DBVT maintenance. */
TKOM_API TKOM_Result __cdecl TKOM_SetDbvtMaintenanceRate(uint32_t enabled);
TKOM_API TKOM_Result __cdecl TKOM_GetDbvtMaintenanceRate(uint32_t* enabled);
TKOM_API TKOM_Result __cdecl TKOM_SetVmAddBatch(uint32_t enabled);
TKOM_API TKOM_Result __cdecl TKOM_GetVmAddBatch(uint32_t* enabled);
/* Legacy ABI. Matrix equality cannot suppress callbacks or spatial changes.
   Activation is unsupported. Use the render-pack static mesh path instead. */
TKOM_API TKOM_Result __cdecl TKOM_SetEntityMatrixFastPath(uint32_t enabled);
TKOM_API TKOM_Result __cdecl TKOM_GetEntityMatrixFastPath(uint32_t* enabled,
    uint32_t* calls, uint32_t* skipped, uint32_t* forwarded);
/* Legacy counters remain zero. */
TKOM_API TKOM_Result __cdecl TKOM_GetEntityTransformChainStats(
    uint32_t* r_update_calls, uint32_t* bbox_calls, uint32_t* bbox_skipped);
/* Experimental, reversible x86 adapter for DefaultPipeline batch-sort jobs. */
TKOM_API TKOM_Result __cdecl TKOM_SetNativePipelineSortParallelism(uint32_t enabled);
TKOM_API TKOM_Result __cdecl TKOM_GetNativePipelineSortState(
    uint32_t* state, uint32_t* workers, uint32_t* submitted,
    uint32_t* completed, uint32_t* native_fallbacks);
/* Entry point for TKOMAttach's remote control thread. */
TKOM_API uint32_t __stdcall TKOM_RemoteControl(void* request);

#ifdef __cplusplus
}
#endif
