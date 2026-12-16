# TKOM Direct3D 9 capture (read-only, menu-only validated)

Files: `TKOMGfxCapture.cpp` (x86 DLL), `TKOMGfxAttach.cpp` (hash-validating injector), `build.ps1`.
Build: `graphics\build.ps1 -OutputTag v1` -> `builds\graphics\v1\`.

Usage (game at menu, no save loaded):
`TKOMGfxAttach.exe <PID> <absolute path to TKOMGfxCapture.dll> start|report|stop|unload`
Refuses unless TKOM.exe/TKOM_dev.exe and the Enforce DLL match the known SHA-256s.
Log: `%TEMP%\TKOMGfx-capture.log`. Self-test (offline only): `TKOMGfxSelfTest.exe <dll>` must print 0.

Mechanism: the IDirect3DDevice9 vtable is a per-device heap copy, so the DLL scans private RW memory for copies matching a
NULLREF reference device (>=115/124 slots equal, Present/DrawPrimitive equal, referenced by a live object) and patches slots
36 device methods; VB/IB/texture Lock slots are patched lazily (resource vtables live in d3d9.dll .rdata). Hooks forward
unchanged; `stop` restores every pointer exactly. No file or code bytes are modified.

## Menu capture result (retail TKOM.exe, 2025 session, 23 s)
- Windowed 1920x1080 A8R8G8B8, 1 backbuffer, SWAP_DISCARD, D24S8 auto depth, interval=DEFAULT(0x80000000), flags LOCKABLE_BACKBUFFER(2)
- Behavior 0x42 = HW vertex processing + FPU_PRESERVE; **not** MULTITHREADED, not PUREDEVICE
- Caps: VS 3.0 / PS 3.0, 4 simultaneous RTs, 16384 textures
- ~300 presents/s (menu uncapped), 128.7 draws/frame avg, 214 max
- 881,885 draws: 881,883 with a vertex shader (fixed-function VS only 2); **zero** SetTransform/SetLight/SetMaterial/SetTextureStageState/SetFVF -> fully programmable pipeline
- DrawPrimitive 44%, DrawIndexedPrimitive 23%, DrawPrimitiveUP 33% (dynamic UP path)
- Render targets: 301,667 SetRenderTarget (all non-null), 294,812 SetDepthStencilSurface, 20,574 StretchRect per 6,854 frames (3/frame)
- No GetRenderTargetData / UpdateSurface / UpdateTexture; no Lock calls in steady state (resources created before capture start are not counted)
- Render thread is a single thread; 2 threads called the device (render + one more)

## D3D9On12 weak points for this workload
- StretchRect (3/frame) and ~44 RT/DS switches per frame are translatable but costly through D3D9On12.
- DrawPrimitiveUP (33% of draws) maps to per-draw upload; expect CPU overhead on D3D9On12.
- Presentation flags LOCKABLE_BACKBUFFER and a windowed DISCARD swap chain need checks.
- Positive: no fixed-function pipeline, no readback, no cross-thread device use. SM3 bytecode maps to D3D9On12's DXBC path.
- Missing: resource creation/lock patterns during level load and mission (only the menu was captured); shader token histograms are empty because shaders were created before capture started.

Next step: capture from process start (needs earlier attach, e.g. suspended launch -> separate approval) or mission capture on a save copy,
then evaluate a D3D9On12 `Direct3DCreate9` redirect as opt-in. No DX12 compatibility is claimed.

## Mission-view state observation (PID 8240, hooks removed)
`builds\graphics\state-cache-v1` records identical device state but does not skip calls unless `TKOM_GFX_ELIDE=1`.
That switch stays off: a second thread touched the device, so the cache disables itself.
12.1 s sample: 32.9 FPS, 5423 draws/frame (2,054,163 indexed), `SetVertexShaderConstantF` 5.37M, `SetStreamSourceFreq` 7.97M, only 15 proven-identical calls before disable.
`SetStreamSourceFreq` means D3D9 instancing is already on this path. Merging the remaining draws needs the instance-buffer layout, which is not established. No visual or FPS gain is claimed.

## RenderInstances contract (retail RVA 0x121560, DEV RVA 0x124350)
Both builds match. Each call receives a `ModelContext const**` and a count. It copies 64 bytes per context into a global constant buffer, at most 54 per draw, then one `SetVertexShaderConstantF` at register c32 (`count * 4` vectors) and one `SetStreamSourceFreq(0, count | INDEXEDDATA)` before `DrawIndexedPrimitive`.
`ModelContext` +0x40 bit mask 0x6 selects a distance override from +0x54; otherwise the slot at +0x30 becomes -1. `IMesh` supplies the primitive type at +0 and the indexed-draw arguments at +0x14, +0x18, +0x1C and +0x20.
The 54 cap is the constant-register file (c32 plus 54*4 reaches c248; 56 would be the absolute limit). Raising it cannot remove the 5423 draws/frame. The frequency-to-draw ratio is about 3.9, which matches one batch frequency plus two stream resets per call, so most groups already contain 54 or fewer instances. The remaining split is the caller grouping by mesh, material and pass, not this cap.
`InstanceBatch.h` models only this proven contract. It is not wired into the game.

## Group builder (retail RVA 0x1B5F70)
The visible record is 12 bytes: a key pointer at +0 and a `ModelContext*` at +4. Instancing is bit 21 of the material flags at +0x1C. Adjacent records join one group only when the key pointer and `ModelContext+0x40` match, up to `min(mesh+0x38, 1024)`. `RenderInstances` then cuts that group into draws of 54.
Compatible objects are therefore already grouped. The 5423 draws/frame are groups that fail this key, mainly materials without the instancing bit, or different meshes. Merging across those keys would change the mesh or material. Reordering the visible list to gather equal keys is not integrated: the pass that owns this list is not proven safe to reorder, so transparency and shadows could change. No live batcher was attached.

## Rebirth pass-7 live gather status

**Current safety status:** Gather activation, including diagnostics, is refused. The existing hook installer can skip threads it cannot open, while its restoration path can write the entry bytes concurrently and without verifying ownership. Neither path guarantees recovery from a partial code write. Earlier Gather builds should not be activated. The separate pipeline-sort adapter is unaffected.

The current furniture-heavy mission view confirmed that the experimental pass-7 hook can be active without changing the checked Steam executable or Enforce DLL. It did **not** confirm usable gathering: the live HUD showed 11,016 fallback calls, zero gathered lists, zero worker tasks/records, zero renderer-consumed records, and zero estimated Draw Calls avoided. The preparation timer accumulated about 6.8 seconds. No performance or visual-equivalence gain is claimed, and the active runtime did not expose a rejection reason.

The next diagnostic build adds per-process rejection counters for invalid lists/records, D3D state, unreadable context flags, no reorder opportunity, no estimated draw reduction, and adaptive worker failure. It also reports the last readable blend, depth-test, depth-write, and stencil states, plus large-list candidates. A `9` in the HUD means that state could not be queried. This narrows the cause without weakening the safety gate. The HUD counters are cumulative; `Draw Calls avoided` is still an estimate from group boundaries, and CPU submission time saved remains unmeasured.

On the subsequent live diagnostic run, 84,393 of 87,020 fallback calls were rejected by the device-state gate; no lists were gathered or delivered to workers. The last readable state was blend=0, depth test=1, depth write=0, stencil=0. This last state does not establish why every preceding call was rejected, nor prove that reordering is safe. The next runtime reduces diagnostic overhead by caching the performance-counter frequency and publishing fallback telemetry every 32 fallbacks, while retaining every safety check and exact cumulative internal counters. HUD snapshots can lag by up to 31 fallback calls when uncontended; successful gather/restore and shutdown still publish. No in-game performance improvement has yet been measured for this change.

The latest live sample recorded 170,485 device-state rejections, 15,854 lists with no reordering opportunity, 125 input rejections, no worker-prepared records and no gathered lists. The sampled device state cannot identify the cause of earlier rejects. The next bundle adds an observed-state rejection-mask histogram and an unavailable-state count; categories in the HUD overlap when multiple state conditions fail. It also separates input rejection causes. Small and oversized lists now take the native fallback before querying D3D.

The gather order cache now compares every captured key and context flag after the hash, caches both no-op and no-savings results, and clears on disable. It never caches object pointers or geometry data: current records are copied anew. This is **not** a static geometry cache; material, transform, lighting, resource lifetime and destruction invalidation remain unproven.

For eligible lists of 4,096 records, the staged parallel scatter writes both the index order and reordered records from an independent snapshot. The intended constructor handoff does not repeat the scatter on the render thread, but is currently disabled. The HUD distinguishes records prepared by workers and handed to the native constructor from tasks merely executed; return from that constructor would not prove GPU presentation. Sequential or unsuccessful worker submission retains the native/serial fallback. The estimated draw counter is not a measured D3D draw count, and the gather timer is elapsed time, not CPU time. These changes remain experimental and require in-game validation; they do not establish that the current state gate alone makes a pass safe to reorder.

### Critical ordering and synchronization limitation

Retail builder `0x1B6240` calls the native ticket wait at `0x142D60` for lists with more than one record **after** the old entry hook runs (`0x1B6254`–`0x1B6274`). Consequently, older Opaque Gather runtimes can read a list before its sort is complete. The last observed live session reported zero successful gathers, not proof that this race is harmless.

The staged experimental preparation path validates the native wait signature and, before reading records, waits on the original ticket using the same manager. The original constructor still performs its own wait. The wait's disassembly reads a bounded ring slot and its generation, and may wait on the manager event; it does not explicitly write the slot, but safe repeated waiting across slot recycling and wakeups is not proven. It also checks each mesh's material pointer at +0x30, the instancing flag at material +0x1C, the renderer at material +0x0C and its `+0x50` vtable entry against the verified `0x121560` renderer. Unknown or non-instanced materials fall back. The draw estimate takes the native mesh +0x38 group cap into account as well as the renderer's 54-instance cap.

Even those checks do **not** prove non-adjacent reordering visually safe: the builder can change material state after the initial D3D snapshot, and depth ties or other pass dependencies may matter. The staged code therefore has an order-contract fallback, but the hook itself is now unavailable pending a safe installer and restoration path. The wait, cache and worker-record paths cannot currently execute in game; no draw reduction or live worker handoff is claimed.

In the staged but currently unreachable diagnostic path, all valid candidate lists increment the order-contract rejection counter. Its HUD value saturates at 32 bits and can lag between publications. D3D state is sampled on the first such candidate and every 32nd thereafter; the counts describe only those samples and may be biased. No frame-time savings are claimed. Telemetry format version 4 requires the matching HUD.

The offline parallel preparation now classifies snapshot keys within worker-owned chunks. The caller merges each chunk's unique-group summaries in first-seen order and computes output offsets; workers scatter the final records. The caller does not repeat the per-record classification or successful scatter. With many unique keys the summary merge can still approach one operation per record, and scheduling overhead may exceed the benefit; no live speedup is claimed. Empty/no-reorder and failed-submission cases retain the existing fallback. The game hook remains unavailable.

An offline x86 microbenchmark (four workers, 200 repetitions per pattern, elapsed wall time including record scatter when required) on this machine found the previous 1,024-record worker threshold slower for interleaved keys: 46.33 vs 15.37 microseconds at 1,024 records and 68.22 vs 54.68 microseconds at 4,096. Unique-key patterns were also slower; all-equal keys at 4,096 were faster (44.85 vs 65.06 microseconds). The staged path now uses a conservative threshold of 4,096 and uses serial preparation below it. These are synthetic, short measurements, not game or CPU-time results; the threshold is not established as optimal for other machines or scenes. Worker-local hash tables were reduced to 4,096 slots; at least two workers share at most 4,096 records, so a table always retains an empty slot. Run `engine\TKOMCore\build.ps1 -Architecture x86 -OutputTag gather-benchmark -RunGatherBenchmark` from `TKOM-Modernization` to repeat offline.

The serial path now bypasses hashing for completely identical keys and emits the identity order. In a subsequent run, the synthetic all-equal case at 4,096 took 7.08 microseconds serial versus 43.03 microseconds adaptive; the adaptive path was also slower for that run's interleaved and unique cases. These results do not justify enabling parallel Gather in game or treating the current threshold as a proven optimization. The key comparison includes flags, material, renderer and group cap.
