# Enforce/Bullet transform adapters

## Retail LTCG target

The inspected `Enforce3_ltcg.dll` x86 build contains these two routines:

| Build | RVA | Native routine | Input | Output |
| --- | --- | --- | --- | --- |
| LTCG retail | `0x90EE0` | `enf::BulletWorld::btTransform2Matrix(btTransform const&)` | 64-byte Bullet transform | 48-byte Enforce `Matrix43` |
| LTCG retail | `0x91120` | `enf::BulletWorld::Matrix2btTransform(Matrix43 const&)` | 48-byte Enforce `Matrix43` | 64-byte Bullet transform |
| DEV | `0x99820` | `enf::BulletWorld::btTransform2Matrix(btTransform const&)` | 64-byte Bullet transform | 48-byte Enforce `Matrix43` |
| DEV | `0x98D80` | `enf::BulletWorld::Matrix2btTransform(Matrix43 const&)` | 48-byte Enforce `Matrix43` | 64-byte Bullet transform |

Both use the x86 `__cdecl` hidden-return-buffer convention. For direct comparison,
the native entry is called as `(output, input)`.

The Bullet transform is four 16-byte rows. Its 3x3 basis is transposed into the
first nine floats of `Matrix43`; translation occupies floats 9–11. The forward
adapter multiplies translation by `32.0f`; the reverse adapter multiplies it by
`1.0f / 32.0f`. The transform's padding lanes are written as positive zero in the
reverse direction. Basis values are copied without arithmetic.

`TKOMCore` now contains SSE2 reconstructions of the two adapters. Their public
entry points validate null buffers and support unaligned buffers. They do not
read beyond the 48-byte or 64-byte input.

## Verification

The x86 harness directly invokes the native routines in both builds at the RVAs
above and compares all output bytes with the TKOMCore adapters over 10,000
deterministic input pairs per build. This includes arbitrary float bit patterns.
Both comparisons passed. The DEV and retail disassemblies have the same data
mapping and scale operations; LTCG has not changed this adapter's behavior.
An initial scan of retail `.text` found no direct `E8 rel32` callers to either
entry. That does not rule out indirect dispatch, function-pointer tables, or
inlined equivalents, and it gives no call-frequency evidence.

This verifies behavior for these adapters only. No engine call site has been
redirected to TKOMCore, and no performance gain is claimed. The functions are
elementary and may be too small to benefit from an out-of-process scheduler or a
call-through hook; their use frequency and frame cost must be measured in a
mission before deciding whether to replace them.

## Bullet version fingerprint

The retail DBVT maintenance routine at RVA `0x32F190` matches the control flow and
field usage in the official Bullet 2.82 `btDbvtBroadphase::collide` source,
including the dynamic and fixed tree incremental optimization budgets and the
`m_fixedleft` countdown. This is a strong version fingerprint for that component,
not proof that every Bullet component in Enforce is an unmodified 2.82 build.
Enforce may contain local changes or files from different Bullet revisions.

Official historical sources used for comparison:

- [Bullet 2.82 `btDbvtBroadphase.cpp`](https://github.com/bulletphysics/bullet3/blob/2.82/src/BulletCollision/BroadphaseCollision/btDbvtBroadphase.cpp)
- [Bullet release history](https://github.com/bulletphysics/bullet3/releases)
