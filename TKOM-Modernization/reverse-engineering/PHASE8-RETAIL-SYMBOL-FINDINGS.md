# Phase 8 — DEV/RETAIL symbol map and targeted findings

## Reproducible export mapping

Run `reverse-engineering/Build-EnforceSymbolMap.ps1` to verify both Binkeep SHA-256 values, read the original PE export tables with `rz-bin`, and regenerate `research/enforce-symbol-map.csv`. The output is joined on the decorated name, never on ordinal. It includes demangled signatures, both PE VAs/RVAs, ordinals, RVA delta, DEV Binkeep size when available, duplicate-name ambiguity, and shared-RVA alias candidates.

The attached metadata hashes match the installed binaries: DEV `803cc812061ee...` and RETAIL `7fe235873ebed...`. Rizin and Binkeep agree on 11,697 DEV and 11,632 RETAIL export records. Each retail export name is represented in DEV; there are 65 DEV-only names. One decorated static-data name occurs twice at distinct RVAs in each PE, so the CSV preserves two ordinal-order occurrences and marks them ambiguous. Ordinals can shift across builds: `CByteInputStream<8192>` has DEV ordinal 8 and RETAIL ordinal 7 while its decorated name is unchanged.

Only two mapped exports retain the same RVA; 11,628 unique-name exports move. This is expected for separately linked builds and does not indicate semantic changes by itself. No distinct decorated exports share one retail RVA in this export set, so this check found no export-level alias evidence of LTCG folding. LTCG can still inline, merge, or remove non-exported functions; proving that needs code/call-graph comparison. `rz-bin -E`/Rizin export data is valuable symbol information, not a decompilation. The PE parser reports the duplicated `SkyDomeRenderer::m_YDistribCoeff` data symbol as `FUNC`; use the decorated/demangled declaration and code references rather than that type field as proof of function behavior.

## ETL sample resolutions

The existing 35.16-second trace contains 16,389 sampled IPs inside the retail engine image; 13,460 are on TID 25592. Mapping the retail RVAs against export starts and checking containment in Rizin gives:

| Retail RVA | Samples | Resolution | Evidence / limit |
| ---: | ---: | --- | --- |
| `0x10CB74` | 458 | `ScriptContext::Run` (`0x10BA60`) | Rizin function range and VM dispatch disassembly contain the sample. |
| `0x10BACD` | 351 | `ScriptContext::Run` | Same function. |
| `0x10D24F` | 195 | `ScriptContext::Run` | Same function. |
| `0x0E9036` | 362 | anonymous code starting near `0x0E9000` | Targeted Rizin analysis estimates a large 3,200-byte, 169-block function. No reliable C++ export name; its generated cdecl prototype is an analysis guess. |
| `0x0E9002` | 237 | same anonymous region | Not assigned to a named subsystem from export names alone. |
| `0x06E23D` | 136 | `enf::strcmp` (`0x06E230`) | Exported scalar string comparison. |
| `0x214FE3` | 130 | `Widget::FindAnyWidget` (`0x214F90`) | Its path enters a critical section and calls `strcmp`; repeated lookup may cost CPU, but caching needs invalidation/lifetime proof. |
| `0x1924BF` | 94 | `BulletWorld::BulletSimulateEvent` (`0x192410`) | Named physics event handler; this sample alone does not establish a safe independent subtask. |

The top three named samples are all in the script VM dispatch loop. `ScriptContext::Run` is an x86 `__thiscall` method with DEV Binkeep size 9,520 bytes; Rizin estimates 6,781 bytes for the retail version and observes 112 loops/375 basic blocks. Its dispatch reads bytecode opcodes and mutates the current script thread, VM stack, and context parameters. Treating the whole function as a parallel job or replacing it wholesale is unsafe. The anonymous region at `0x0E9000` is an important next target because it has substantial sampled cost, but its identity and inputs need further reconstruction before any change.

The previously tested SSE2 `strcmp` replacement was not retained: it passed equivalence checks but lost on common short-string cases in a focused microbenchmark. The ETL assigns only about 0.83% of engine samples to `strcmp`; that does not justify adding a slower hook. This keeps the original game path untouched and avoids claiming an optimization without a demonstrated benefit.

## Priorities grounded in the export map

- **CThreadManager:** exported retail entries include `Submit(CThreadJob*)` at `0x142A30`, `Run()` at `0x142BC0`, `WaitForIdle()` at `0x142DE0`, `Dequeue()` at `0x142930`, `Enqueue(CThreadJob*)` at `0x142890`, and `WaitFor(unsigned)` at `0x142D60`. The existing thread-manager reconstruction records a bounded queue, semaphore wakeup, single worker per manager, two distinct manager slots, and caller-side completion dependencies. Do not infer extra worker capacity from the queue or submit API.
- **ScriptContext:** `Run` is the strongest measured CPU candidate. Its VM state is mutable and serialized by the current call path; first recover opcode-level pure computations and their input/output state before attempting off-thread work.
- **MemoryManager:** the export map exposes allocation/free and statistics APIs, but symbol presence does not identify contention. No allocator patch follows from these names alone.
- **Renderer / ResourceManager:** many names are available for targeted tracing. Renderer samples and resource-loader existence do not demonstrate redundant work or a safely parallelizable task in this trace.
- **Bullet:** the map exposes engine wrappers and Bullet types. The sampled `BulletSimulateEvent` is a concrete place for targeted call-tree and dependency reconstruction; no replacement was integrated from symbol data alone.

## Confidence boundaries

Decorated names give strong ABI clues on this PE32 MSVC build (`QAE` member methods are `__thiscall`; `YAH` free/static functions are `__cdecl`), and Rizin demangling supplies parameter/return declarations. They do not prove object layout, ownership, side effects, exception behavior, or thread safety. The retail Binkeep extraction has no function-range list, so its function sizes and containment require targeted Rizin analysis. No source changes have been made to Steam executables or engine DLLs, and this work claims no in-game acceleration.
