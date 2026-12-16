# TKOMCore 0.3.1

Standalone x86 native runtime, built for controlled in-process use. It does not patch game files or install a proxy DLL. One exact-build, opt-in Enforce code patch is now available and can be reverted while the game is running.

## Build and run the x86 validation harness

From the project directory in PowerShell:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\engine\TKOMCore\build.ps1 -Architecture x86
```

This builds `builds/x86/TKOMCore.dll` and `builds/x86/TKOMCore_tests.exe`, then runs the scheduler and captured-VM tests without loading any installed game DLL. Artifacts are ignored by Git and can be rebuilt from source.

Tests that load native Enforce code are deliberately separate. To opt in, pass `-RunNativeEngineTests`; the script first checks the SHA-256 identities of both game executables and both Enforce DLLs against the audited retail/DEV builds, and refuses a mismatch. Those tests load the engine DLLs into the test process and invoke selected routines on test-owned data; they do not attach to or modify a running game. Run them only when willing to accept a test-process crash if a native assumption is wrong.

## Runtime components

- Topology detection uses active Windows processor groups and physical-core records. The default pool leaves one logical processor for the host when possible and caps at 32 workers.
- Persistent workers consume priority queues backed by intrusive task links. Queue insertion and removal do not allocate, including when a worker publishes a completed task's successors. A worker prefers its own queue, then the external queue, then steals from other workers.
- Immutable task graphs validate edge bounds, duplicate edges and cycles before any callback starts. Dependencies publish successors only after all prerequisites finish.
- Worker pools can grow at runtime from 1 to 32. Live shrinking is not supported in this ABI; `TKOM_DestroyScheduler` drains all submitted work and joins every worker.
- Sequential execution is explicit or is used when worker startup fails and the fallback flag is enabled.
- C++ exceptions from callbacks are counted and surfaced as graph errors; dependent tasks still run so graph completion cannot hang on an exception.
- The C ABI includes aligned allocation/free and a serialized caller logging callback.
- Binary profiles use exact SHA-256 pairs for the inspected retail and development builds. Export lookup uses `GetModuleHandle`/`GetProcAddress` only after host and Enforce file identity checks. It never loads an engine DLL and never invokes the returned function.
- The experimental `TKOM_SetDbvtMaintenanceRate` feature accepts only the exact retail `TKOM.exe + Enforce3_ltcg.dll` profile. It changes the immediate byte at engine RVA `0x32F1CE` from `05` to `07` (`sar edx, 5` to `sar edx, 7`), reducing the variable fixed-tree rebalance budget to roughly one quarter per call while preserving the engine's minimum pass and native tree routine. It validates file hashes, mapped image bounds, and the complete live instruction before using an interlocked compare-and-swap on that single byte, then flushes the instruction cache and verifies the whole instruction. A caller currently executing the instruction observes either the original or new immediate; the opcode and instruction length never change. Concurrent feature requests are serialized in TKOMCore. `TKOM_SetDbvtMaintenanceRate(0)` restores the original byte. The feature does not run automatically.

`TKOM_TaskDesc::context` must remain valid until its graph completes. The caller must not destroy a graph while other API calls still reference it. Logging callbacks are serialized and must not re-enter TKOMCore.

Windows worker descriptions follow `Rebirth.<family>.Worker.<01…32>`. `TKOM_CreateSchedulerForFamily` selects Sort, Physics, Render, Simulation, Scripting or Shared. The default scheduler uses Shared. The sort adapter uses Sort.

`%LOCALAPPDATA%\TKOM-Rebirth\Logs\workers-<PID>.log` records each worker's start and stop, its first completed callback, and checkpoints during work. `cpu_total_us` is the cumulative CPU time on that Windows TID. `native_pipeline_sort` and its delta count only completed Enforce sort callbacks on that worker. `TKOM_WORKER_LOG_DIR` can override the log directory, including for isolated test runs.

## Validation performed

The x86 harness checks topology, aligned memory, runtime pool growth, four-way execution, dependency publication and cycle rejection. A separate active-growth case expands a live two-worker pool while a root task is held, then completes 1,024 dependent tasks exactly once. It also checks exception accounting, log delivery, timeout behavior, sequential ordering, unknown-host refusal, both exact binary profiles, refusal to resolve exports or activate native features in a non-game host, the DBVT patch-site bytes, and shutdown while work is active. The current machine reported 16 logical processors and 7 physical cores; the harness observed 4 simultaneous callbacks. The current 0.3.1 source passed its offline scheduler and VM tests.

## Rebirth V3 capture batches

The batch APIs for Bullet transform conversion, AABB overlap counts and VM control flow share the existing scheduler. Callers capture immutable inputs on the owning thread, supply non-overlapping output arrays, and receive results after the caller and workers complete their ranges. Results follow input order. The caller can then commit results on the owning thread. Small batches, null schedulers and calls from a scheduler callback use the serial path. The worker path preserves the caller's SSE rounding and exception settings and merges the resulting exception flags.

Set `TKOM_SCHEDULER_WORKER_ONLY_BATCHES` to submit every supported batch range to pool workers, even for small batches. The synchronous APIs wait and report unavailable execution as an error in this mode. `TKOM_SubmitAabbSnapshotQueries` also provides a worker-only asynchronous path that returns a handle for later wait and destruction. The caller retains the snapshot and buffers until the batch completes.

The exact-build sort adapter has routed real Enforce work in a mission. It remains opt-in because it has not produced a repeatable frame-time benefit. The V3 snapshot batch APIs currently have offline validation. They still require a verified capture and commit point before they can process live Enforce objects. The DBVT maintenance option is also experimental.
