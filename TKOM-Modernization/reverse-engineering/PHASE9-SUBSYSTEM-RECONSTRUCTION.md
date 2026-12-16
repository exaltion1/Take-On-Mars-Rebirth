# Retail subsystem reconstruction: VM and spatial hierarchy

This is the first data-layout pass for the exact retail `Enforce3_ltcg.dll` build. The checked header at `reverse-engineering/include/EnforceRetailSubsystemLayouts.hpp` is a byte-layout record, not a live replacement or hook interface.

## Script VM

The retail symbol map identifies `ScriptContext::Run` at RVA `0x10BA60`, `PushCall` at `0x10ADD0`, `IPushCall` at `0x10AE80`, `PopCall` at `0x10AEC0`, `CreateThread` at `0x10AD30`, and `ScriptThread::PushStack` at `0x109990`.

Disassembly establishes the following frame lifecycle:

1. `CreateThread` requests an allocation of `0x1C30` bytes and initializes fields at thread offsets `0x20` through `0x2C`. It links the new thread into `ScriptContext+0x184` and stores its context pointer at `+0x24`.
2. `PushStack` increments the depth at `ScriptThread+0x28`. A resulting value of `0x80` returns null, so the byte layout has 128 slots but this push path accepts at most 127 active frames. The frame array starts at `+0x1030`, has a `0x18` stride, and ends exactly at the requested allocation size.
3. Each push writes six 32-bit words only partially: word 0 receives `Funct+8`, word 1 the `Funct*`, word 2 the `Instance*`, word 3 zero, word 4 `ScriptThread+0x2C`; word 5 is untouched by this path. Names are intentionally provisional in the C++ layout.
4. `PushCall` resolves the function from a module/class table or instance class table, calls `PushStack`, and raises the VM's `Stack overflow` error on null. `PopCall` has two loops and updates frame/thread state, so frame mutation has a strict owning-thread contract.
5. `Run` fetches an opcode byte, dispatches opcode values 1–28 through a 28-entry indirect table, and sends values at or above 29 to a separate variable/reference path. Its hot path increments context execution state and repeatedly mutates the active thread/frame. Equal table entries for opcodes 21/22 and 25/26 indicate shared handlers, not proven semantic equivalence.

The capture sampled `ScriptContext::Run` heavily on the main game thread. That supports prioritizing VM reconstruction, but not parallelizing `Run`: its instruction pointer, frames, context counters, error state and object references are mutable. A future safe boundary must be identified within handlers and must copy all inputs before worker execution, then commit results on the owning thread.

## Spatial hierarchy

The symbol map exposes the public world-query surface (`QueryEntitiesByAABB`, `QueryEntitiesBySphere`, line/OBB/frustum variants, `GetRootNode`, and `FindBBoxTopNode`) over opaque `World::_WNode*` values. Separately, the sampled retail region around RVA `0x34B740` is an anonymous tree-maintenance routine; it should not yet be conflated with `_WNode` or Bullet's DBVT.

At RVA `0x34B8C0`, the insertion routine chooses between existing branches by comparing the L1 distances between each branch's AABB center and the incoming AABB center. It descends through a branch while the selected node is internal. At a leaf, it takes the cached internal node from tree-header offset `+4`, or allocates a 48-byte parent when the cache is empty; it then links the old leaf and incoming leaf beneath it, combines their bounds with SSE, and splices the new parent into the previous parent (or installs it as root).

At RVA `0x34B740`, the removal/refit routine:

- manipulates a parent link at node `+0x20` and two branch links at `+0x24/+0x28`;
- combines two four-float bound vectors at `+0x00/+0x10` with SSE `minps`/`maxps`;
- compares the six spatial components and walks toward the parent only when the aggregate bounds change;
- stops propagation once the parent's bounds already match;
- removes the old internal parent from the active tree and places it in the one-entry cache at tree-header offset `+4`, freeing the previously cached node if occupied.

The insertion path requests `0x30` bytes only when the one-node cache is empty, then initializes the two bounds vectors and three links. The C++ record therefore pins down a 48-byte node with bounds, three links, and one still-opaque dword; the tree header has a root pointer at `+0` and a recycled internal-node pointer at `+4`. Together, insertion and upward refit form a mutable binary AABB hierarchy with a one-entry node cache. The trace places substantial samples in both routines, but it does not identify which callers or scene phase own the tree. No worker handoff is safe until that ownership, mutation epoch, query readers, and node lifetime are recovered.

## Next reconstruction boundary

Recover the remaining frame fields and opcode semantics by tracing each table target into its state reads/writes; then compare against DEV at matched symbols. For spatial structures, trace constructors, insertion/removal, query entry points, and the renderer/world callers to distinguish the anonymous scene hierarchy from `World::_WNode` and Bullet. Only after those lifetimes are clear should a capture/compute/commit adapter be considered.

### Retail owner and native comparison

The two calls from RVA 0x32F1B0 and 0x32F1D8 pass the Bullet broadphase subobjects at offsets 0x04 and 0x2C to incremental maintenance at RVA 0x34BF80. That routine walks to a leaf and invokes removal at 0x34B740 and reinsertion at 0x34B8C0 on the same subobject. This connects the sampled AABB routines to the dynamic and fixed Bullet trees described in DBVT-MAINTENANCE.md.

The retail x86 test creates leaves through RVA 0x34BF00 and lets the native routines allocate and recycle internal nodes. The leaf wrapper reads eight bounds words, stores its payload at +0x24, clears +0x28 and increments the tree counter at +0x0C. The harness tests leaf alignment, payload, ordered child links, parent links, identity and XYZ bounds after 24 inserts, 24 remove/reinsert operations and 24 final removals. It releases detached leaves and the final cached node through the retail deallocator. Operations run on private trees in the test process. Query callback order and synchronization in mission remain unverified.

Removal takes the tree in ECX and the leaf in EDX. Insertion takes the tree in ECX, the starting node in EDX and a caller-cleaned stack argument for the leaf. The test starts insertions at the root and at selected internal and leaf nodes. Reinsertions use the root or climb zero to three links from the removal anchor.
