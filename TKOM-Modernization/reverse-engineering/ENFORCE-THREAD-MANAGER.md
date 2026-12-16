# Enforce native thread manager — first map

Static work used `rz-bin` and Rizin from the installed Rizin/Cutter package. Ghidra is not installed. The available Rizin build has an x86 disassembler but no `pdc` decompiler command; the `pdg` Ghidra decompiler plugin also reports that no function exists until a function is analyzed. Findings below come from export names and disassembly, not reconstructed source.

## Build identity and exported entry points

Both engine DLLs are PE32 x86, linker version 12.00, image base `0x10000000`. Rizin reads the embedded debug-path string `E:\TKOM\EnforceNG\Enforce SDK2.1\lib\Win32\enforce.pdb`; that PDB is not present in the install. The names shown below are exported and demangled by Rizin.

| Method | `Enforce3.dll` RVA | `Enforce3_ltcg.dll` RVA | Confidence |
| --- | ---: | ---: | --- |
| `CThreadManager::Start(uint, char const*)` | `0x000F3190` | `0x000E7D00` | high, export + disassembly |
| `CThreadManager::Submit(CThreadJob*)` | `0x00143C40` | `0x00142A30` | high, export + disassembly |
| `CThreadManager::Run()` | `0x00143AF0` | `0x00142BC0` | high, export + disassembly |
| `CThreadManager::WaitForIdle()` | `0x00143E70` | `0x00142DE0` | high, export + disassembly |
| `CThreadManager::Dequeue()` | `0x001437C0` | `0x00142930` | high, export + disassembly |
| `CThreadManager::Enqueue(CThreadJob*)` | `0x00143800` | `0x00142890` | high, export; not yet fully disassembled |

The methods have MSVC x86 `__thiscall` signatures. Their RVAs are different across the retail LTCG and development DLLs, so addresses must never be copied between them. The object offsets also differ in the two disassemblies; this is enough to reject guessed cross-build struct layouts.

## Queue and worker behavior visible in disassembly

- `CThreadManager::Start` in the LTCG DLL calls Win32 `CreateThread`, sets a thread priority, then resumes the thread. One call starts one manager thread; the number of manager instances created by the game is not known.
- `Submit` uses a bounded ring queue. The disassembly indexes 16-byte queue entries, reserves a queue index with `lock xadd`, writes a state and `CThreadJob*`, then releases a semaphore. If the queue is full, it waits on the manager's synchronization event and retries.
- `Run` waits on that semaphore, uses `lock cmpxchg` around the manager's queue state, dequeues a job, and invokes a virtual function through the job's vtable. `WaitForIdle` loops while the ring queue is non-empty and waits on an event.
- The game executables import `CThread::Start`, synchronization classes and script-thread methods, but not the manager/job methods above. Thus Enforce contains a real job manager, while the application's direct use of it and its instance count remain unknown.
- These facts establish an existing native job mechanism. They do not establish that every job is independent, how many manager objects exist, whether callbacks are deterministic, or whether the game currently runs jobs concurrently.

## Object construction and lifetime evidence

Disassembly of the DEV exports establishes the following relative layout facts for `CThreadManager` (the LTCG offsets are different and must not be reused):

| DEV offset | Evidence | Current interpretation |
| ---: | --- | --- |
| `+0x000` | constructor writes `CThreadManager::vftable`; destructor writes it again before virtual calls | primary polymorphic base/vtable pointer |
| `+0x000..+0x113` | calls `CThread` constructor with the second constructor argument | inherited `CThread` storage; exact size not proven |
| `+0x114` | `CCyclicQueue<QueueItem>` constructor, capacity from first argument | queue object begins here; destructor frees its buffer here |
| `+0x128` | `CSemaphore` constructor with initial count 0, maximum capacity+1 | semaphore subobject |
| `+0x130` | explicitly zeroed before event construction | manager run/stop state used with atomic operations |
| `+0x134` | `CEvent` constructor with two true flags | event subobject used to wait for queue space |
| `+0x13c` | Win32 `InitializeCriticalSection` | critical section subobject, destroyed after worker shutdown |

The constructor delegates the stack-size argument to `CThread`, initializes the bounded cyclic queue, then the semaphore, event and critical section. Its epilogue is at `this+0x13c`; object allocation size has not yet been confirmed from a caller, so no `sizeof` claim is made. The destructor first waits for idle, sets the stop state under the critical section, releases the semaphore to wake the worker, waits for thread exit, then destroys the critical section, event, semaphore, queue buffer and `CThread` base in reverse order. This establishes that a manager cannot safely be fabricated from a guessed byte layout: it owns OS synchronization objects and a live worker lifetime.

In both builds, `CThreadJob`'s exported default constructor and destructor only install the base vtable pointer. The base object therefore has at least a vptr, but this alone does not establish a safe concrete job size or callback ABI. The vtable data differs across the two binaries and is not yet resolved to a complete slot map. No compatibility declaration for user-created jobs is emitted.

## Native submission call sites

Rizin cross references in the DEV build show direct calls to `CThreadManager::Submit` from:

| Enforce caller | Observed implication | Limit |
| --- | --- | --- |
| `World::RenderNode(Pipeline*, MNode*, unsigned)` | render-node work is submitted through the manager on multiple branches | the exact concrete job callback and manager index remain unresolved |
| `DefaultPipeline::Render()` | the default render pipeline submits jobs on several branches | call presence does not prove which branches ran in the observed install |
| `ParticleEffect::UpdateAnim(Entity*, VObjectInstance*, float, unsigned, AnimMovement*)` | particle animation submits jobs | no proof yet that those jobs are safe to relocate or change |

Direct call-site RVAs are stable for these exact file hashes only:

| Caller | DEV RVAs | LTCG RVAs |
| --- | --- | --- |
| `World::RenderNode` | `0xF09EB`, `0xF09F8`, `0xF0D1F`, `0xF0D2C` | `0xEBE27`, `0xEC0CC`, `0xEC0DD` |
| `ParticleEffect::UpdateAnim` | `0x163D13`, `0x163D2C` | `0x15E60A`, `0x15E626` |
| `DefaultPipeline::Render` | 12 sites, `0x1B1755` through `0x1B1A1B` on the listed branches | 7 sites, `0x1B53EB` through `0x1B55FC` on the listed branches |

The optimized versions retain all three caller families, with fewer explicit call instructions after LTCG. These counts are static code-site counts, not jobs-per-frame or dynamic execution counts.

The first concrete task family is now partially mapped. In DEV `World::RenderNode` writes a job vptr at `0x1038B568` (RVA `0x38B568`), then initializes fields through offset `+0x20` before submitting it. The first vtable slot resolves to `0x100F2280` (RVA `0xF2280`); the same code has an inline fallback call to this routine when the job path is not available. In LTCG, the corresponding vptr is `0x1039F898` (RVA `0x39F898`) and callback `0x100E8C50` (RVA `0xE8C50`). Both callbacks read the first job fields and engine/world global state. This makes the work concrete, but its captured pointers and global dependencies are precisely why it must not be copied to another scheduler without a lifetime/dependency proof.

`Run` in LTCG invokes the job vtable's first slot with the job as `this`, stores its integer return in `QueueItem+8`, then invokes the second slot with argument `1` and clears `QueueItem+4`. This strongly indicates a result-producing execute callback followed by a virtual cleanup/deleting path. The default `CThreadJob` destructor itself only restores the base vtable; the concrete slot-1 cleanup behavior must be mapped per derived job. The queue item fields `+0` (state), `+4` (job pointer), and `+8` (result) are visible in this consumer. No job should be fabricated or retained past that cleanup call.

The engine constructor also confirms two manager instances in the LTCG binary: it initializes manager slots 0 and 1 with queue capacity `0x100` and stack size `0x18000`, starts a Win32 thread for each, names them `JobManager1` and `JobManager2`, and resumes both. The DEV constructor has two corresponding manager constructor calls and the same thread names. The initial static pass did not include a live process sample; see the Phase 4 section below for later thread observations.

`Engine::GetThreadManager(index) const` is exported in both builds. DEV RVA is `0x3fdb0`; LTCG RVA is `0x382a0`. The implementation loads a pointer from `this + 0x34 + index*4` and returns it. The LTCG Engine constructor clears `0x80` bytes at `this+0x34`, consistent with a 32-entry pointer array, but only slots 0 and 1 are statically initialized in the inspected constructor. This does not make the getter safe to call without a validated `Engine*` and engine lifetime.

## Phase 4: native worker count and live observation

The Engine constructor contains two explicit manager-allocation/start blocks, not a read of a worker-count option. The DEV code allocates `0x154` bytes per manager; LTCG allocates `0x54` bytes per manager. Both pass queue capacity `256` and stack size `0x18000`, then store the objects in slots 0 and 1. The other 30 pointer slots are zeroed. No configuration read or loop controls these two startup blocks. The differing allocation sizes and layouts make any shared guessed struct or fixed constructor patch unsafe.

Each manager's `Start` creates one OS thread and stores a single handle at `this+0x0c` and one thread ID at `this+0x10`. It has no worker-count argument beyond thread setup, no handle array, and `Kill` releases one semaphore token and waits on the one stored thread handle. The queue is a 256-entry ring and has synchronization around its indices, but that does not supply a supported multiworker lifecycle. Starting the same object repeatedly would overwrite the stored handle and leave shutdown ownership incomplete. Creating more managers in unused slots would instead create new queues; native call sites assign work by manager slot, so those queues would remain unused until the distribution sites and shutdown owner were changed.

The two slots also have distinct observed roles. `World::RenderNode` submits its concrete render-node job through Engine slot 1 (`Engine+0x38`). `DefaultPipeline::Render` uses slot 0 (`Engine+0x34`) for a repeated group of render jobs and separately submits/waits through slot 1. Its manager-1 `WaitFor` call is an explicit dependency boundary. Reassigning these tasks across a larger pool without reconstructing the completion and ordering semantics would change frame behavior.

### Resource and audio worker families

The runtime contains additional persistent Enforce threads that are not `CThreadManager` workers:

| Creation site | Thread name | Stack | Work loop |
| --- | --- | ---: | --- |
| `IResourceManager::Init` LTCG RVA `0x1ACD3E` | `ResourceLoader` | `0x80000` (512 KiB) | `ResourceLoaderThread::Run`, waits on the resource semaphore, dequeues `LoadResource`, calls its virtual load method, and enqueues the completed result |
| `XAudio2System::Initialize` LTCG RVA `0x2CF21C` | `XAudio2Stream` | initialized by its embedded `CThread` object | `NotificationProc` |

`ResourceLoaderThread::Run` processes shared `IResourceManager` state and uses a manager semaphore plus atomic state fields; its presence alone does not establish that multiple resource consumers are safe. `ResourceLoaderThread::Start` also owns only one CThread handle, and `IResourceManager::Init` constructs and starts one resource-loader object. No resource-worker-count option was found.

### Live session

Steam's installed AppID is `244030`. The target was visible from the elevated process observer as PID `5752`, session `4`, window title `Take On Mars`, image `TKOM.exe`; the loaded engine was the exact `Enforce3_ltcg.dll` profile. The low-integrity PowerShell sandbox could not enumerate or open the ordinary user process (CIM was unavailable, `tasklist` returned a credential error, and process access returned `ERROR_ACCESS_DENIED`). The same-session elevated observer could see and query it; this was an execution-isolation issue, not a game protection or an absent Steam installation.

TKOMAttach validated the executable/engine hashes, loaded `builds/x86/TKOMCore.dll`, and confirmed the module in the process. A read-only five-second sample found 32 total process threads. Four threads had Win32 start address `Enforce3_ltcg.dll+0x142690`, the shared `CThread` entry routine. Their CPU deltas were `0.0 ms` in the sample at the menu; three were waiting on `UserRequest` and one on `ExecutionDelay`. Static create sites account for two `JobManager` threads, one `ResourceLoader`, and one `XAudio2Stream`; the thread-start address is shared, so the four IDs cannot individually be assigned to those names from this snapshot. The engine raises the legacy debugger thread-name exception (`0x406d1388`) rather than calling `SetThreadDescription`, so Windows' process thread-name field is blank.

**Expansion decision:** the current engine has no configurable worker count and no safe extension point yet for adding workers to the existing two managers. A multiworker change would need per-worker ownership and stop/join handling, preserved routing for slots 0 and 1, and cleanup coordinated with engine shutdown. Those paths are not proven. The additional resource thread is also a separate single-consumer system. TKOMCore remains loaded but idle; no native task is redirected and no performance gain is claimed. Do not write to manager slots 2–31 or start extra `Run` loops until the teardown/routing contract is reconstructed.

### Direct export/API findings

The exported `CThreadManager` methods use MSVC x86 `__thiscall`; `Submit(CThreadJob*)` returns `unsigned`, `WaitFor(unsigned)` returns `int`, and `Start(unsigned, char const*)` returns `bool`. The destructor is virtual and the vtable includes `Run` and `Kill`, but a complete reliable slot map and job callback signature still need address-level validation. The manager's constructor accepts two unsigned values; use sites above show them as bounded queue capacity and delegated thread stack size. No exception boundary has been established for job callbacks: do not assume thrown C++ exceptions are contained by the worker loop.

## Executable-side interfaces

Rizin's import tables for both `TKOM.exe` and `TKOM_dev.exe` include `CThread::Start`, `CThread::WaitForExit`, `CSemaphore`, `CEvent`, `ScriptContext::CreateThread`, and `ScriptContext::FlushThreads`. They do **not** import `CThreadManager` or `CThreadJob` methods directly. Both import `Engine::RenderFrame`, `World::UpdateEntities`, and `World::UpdateEntity`. Those are useful named boundaries, but their presence alone does not reconstruct the frame/simulation loop or its call order.

**Confidence:** high that the listed PE imports and exports exist; high for the queue/wakeup operations directly visible in the listed machine instructions; low for runtime worker counts or game-thread call graphs at the time of this static inspection. The later live session is recorded above.

## Integration decision

Do not submit TKOMCore callbacks through Enforce `CThreadManager` yet. The `CThreadJob` virtual layout, construction/destruction rules, allocator ownership, manager lifetime, callback restrictions and game call sites remain unverified. TKOMCore's validated export resolver intentionally returns an address only for an exact host/DLL hash pair and never calls it. The standalone scheduler is the concrete multicore implementation available now; binding it to engine state awaits a proven task boundary.

## Exhaustive static submission audit

The following inventory was collected from the installed Enforce DLLs after checking their SHA-256 hashes against the audited builds above. Rizin `axt` reports these direct references to `CThreadManager::Submit`; they are code-site counts, not runtime submission counts. These call sites are inside Enforce, not the game executable. The executable import tables do not statically import `CThreadManager` or `CThreadJob` methods. The inventory cannot rule out a caller that resolves an address dynamically at runtime.

| Caller | DEV Submit call-site RVAs | LTCG Submit call-site RVAs |
| --- | --- | --- |
| `World::RenderNode` | `0xF09EB`, `0xF09F8`, `0xF0D1F`, `0xF0D2C` | `0xEBE27`, `0xEC0CC`, `0xEC0DD` |
| `ParticleEffect::UpdateAnim` | `0x163D13`, `0x163D2C` | `0x15E60A`, `0x15E626` |
| `DefaultPipeline::Render` | `0x1B1755`, `0x1B1764`, `0x1B17DF`, `0x1B17EE`, `0x1B185B`, `0x1B186B`, `0x1B18B0`, `0x1B18C0`, `0x1B1931`, `0x1B1941`, `0x1B19A1`, `0x1B1A1B` | `0x1B53EB`, `0x1B5458`, `0x1B54B6`, `0x1B54ED`, `0x1B554C`, `0x1B559A`, `0x1B55FC` |
| **Direct sites** | **18** | **12** |

### Concrete job families and manager routing

Observed vptrs and callback addresses differ between the DEV and LTCG builds; none of these addresses is a cross-build ABI. The first virtual slot is called as the job body and its integer return is stored as the queue result. The second slot is called with argument `1` for cleanup, then the queue's job pointer is cleared. These are native allocator- and vtable-owned objects, not TKOMCore task records.

| Caller family | Build-specific evidence | Observed routing and boundary | Remaining contract gap |
| --- | --- | --- | --- |
| World render-node work | DEV vptrs `0x1038B568` and `0x1038B570`; first slots `0x100F2280` and `0x100F1BC0`. LTCG vptrs `0x1039F898` and `0x1039F890`; first slots `0x100E8C50` and `0x100E9BF0`. | Uses Engine manager slot 1. Two DEV branches also call `Submit(0)`; fallback callback paths exist in the caller. No matching `WaitFor` occurs in `World::RenderNode`. | Job fields include captured engine/world/render pointers; concrete object ownership and safe completion lifetime are not established. |
| Particle animation | DEV creates a job through helper `0x10158690`; LTCG uses helper `0x1015DE90`. | Uses Engine manager slot 1. Both builds have a null-submit branch. No matching `WaitFor` occurs in `ParticleEffect::UpdateAnim`. | Factory-returned concrete vptr, captured-object lifetime, allocator pairing, and callback thread-safety are unresolved. |
| Default pipeline batch | DEV vptr `0x10393B04`, first slot `0x101B71B0`; LTCG vptr `0x103A6AF0`, first slot `0x101B4BD0`. Repeated jobs are 8-byte small-block allocations with a descriptor pointer at `+4`; cleanup slots are DEV `0x101AF0D0` and LTCG `0x101B4BF0`. | Repeated batch submissions use Engine manager slot 0. The callback sorts a 12-byte-entry array in place; the pipeline stores each Enforce ticket in its descriptor and waits before consuming the array. | The array/key lifetime is part of the native pipeline contract. Runtime range overlap is guarded, but there is no live-game evidence yet that offloading improves frame time or that all external key mutations are quiescent. |
| Default pipeline final/event work | DEV vptr `0x10393B74`, first slot `0x101B71A0`; LTCG vptr `0x103A6AB4`, first slot `0x101B51C0`. | Uses Engine manager slot 1, stores the returned ticket, and calls `WaitFor` on that manager (DEV RVA `0x1B1A8B`; LTCG RVA `0x1B5649`). | The wait is part of the render ordering contract; substituting another ticket namespace would require replacing the associated wait path too. |

The vtable data also contains build-specific second-slot cleanup targets (`0x100ED410` / `0x100ED3E0` for the two DEV world vptrs; `0x101AF0D0` / `0x101AF0A0` for the DEV pipeline vptrs; `0x100E9B80` / `0x100EA2B0` for the LTCG world vptrs; `0x101B4BF0` / `0x101B51D0` for the LTCG pipeline vptrs). Recording those pointers does not establish whether the methods destroy, recycle, or otherwise transfer ownership of each object. In particular, the particle factory's concrete vtable and cleanup pairing have not been identified.

### Submission/completion contract and redirection decision

- Each manager owns one worker and a bounded 256-entry ring. `Submit` reserves a queue sequence using an atomic increment, writes the job pointer into a 16-byte queue record, and releases the manager semaphore. When the ring is full it waits for queue space and retries.
- The worker marks the record active, calls the job's first vtable slot, stores its integer result, invokes the second slot with `1`, clears the job pointer, and publishes completion. `WaitFor(ticket)` derives a ring slot and generation from the native ticket, waits until the record reaches its completed state, then returns the stored result. `WaitForIdle` and shutdown also depend on native queue and worker state.
- DEV and LTCG have different manager layouts, queue offsets, job vptrs, and function RVAs. TKOMCore tickets are not Enforce tickets. Redirecting `Submit` alone would leave native `WaitFor`/`WaitForIdle`, ring-capacity backpressure, job cleanup, and shutdown unsatisfied. Replacing only the `Submit` result or returning a fabricated native ticket is not safe.
- Several callers visibly submit zero on an allocation/factory branch. In the inspected DEV `Submit` path, the argument is written into the queue record without a null check; the worker reads the job vptr before checking the pointer for cleanup. This is inconsistent with those caller branches. Their reachability and intended null semantics are unresolved; no in-game allocation-failure experiment was performed.
- The render and particle callbacks touch engine-owned state and have no demonstrated synchronization or thread-safe lifetime contract. A strict adapter cannot safely transfer them to TKOMCore without knowing object sizes, allocator ownership, callback effects, required ordering, and cleanup rules. Routing the jobs to another worker would change which thread executes those callbacks even if their arguments were copied.

**Audit-time decision:** no submissions were redirected until the lifecycle and call-site analysis was complete. The subsequent bounded implementation below supersedes that decision only for the statically verified pipeline batch-sort vtable. World-render, particle, and final/event jobs remain on Enforce.

## Experimental pipeline-sort adapter

The DEV callback `0x101B71B0` and LTCG callback `0x101B4BD0` both dispatch to the batch sorter. The sorter compares three fields from each 12-byte entry, including read-only key fields at offsets `+0x40` and `+0x48` of a referenced object, and swaps the array entries in place. The complete inspected sort bodies have no external calls or writes outside the entry array. The 8-byte job object is retained by an Enforce-queue proxy; its original callback return value and scalar-deleting finalizer are preserved. For valid builds, the adapter verifies the job vtable and both virtual slots before wrapping it.

The adapter patches only the build-specific `CThreadManager::Submit` prologue in process memory, after exact executable/engine SHA-256 validation. It forwards proxies to the original manager through a trampoline, preserving Enforce ticket generation, wait semantics, queue capacity/backpressure, completion order, and cleanup ownership. Before the first routed job it calls the native manager's `WaitForIdle`. Every routed callback is submitted as a one-task TKOMCore graph. Active buffer ranges are tracked; if a new range overlaps, that proxy deliberately runs on the original Enforce worker rather than occupying a TKOM worker. A graph-allocation failure also falls back on the Enforce worker. Invalid layouts, an unexpected job type on the captured manager, or adapter allocation failure latch future submissions to native-only until disabled. Null submissions are passed to the original `Submit` untouched.

The static sorter only writes array entries, but no live test has yet measured concurrent key mutation from other engine subsystems. This feature therefore remains disabled by default, is x86-only, and is experimental. It does not redirect world-render, particle, or final/event jobs. Installation/restoration verifies the original/detour bytes and suspended instruction pointers; any mismatch or inability to suspend the process threads refuses the patch. Normal `sort off` restores the Enforce prologue and drains adapter proxies before scheduler destruction. No Steam file is changed.

The x86 runtime build and its offline scheduler suite pass. The adapter has not been activated in a game process, so native callback timing, render correctness under live load, and frame-time impact remain unverified. The next validation step is a controlled, reversible in-game run at a stable menu/idle point after confirming the currently installed hashes again; the feature should be disabled immediately if rendering or ticket waits diverge.
