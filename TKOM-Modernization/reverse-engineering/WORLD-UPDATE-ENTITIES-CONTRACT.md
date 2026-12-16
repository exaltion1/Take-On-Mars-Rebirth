# World::UpdateEntities contract (retail profile)

The owner traversal remains native. RVAs
are for the verified `Enforce3_ltcg.dll` SHA-256 profile and are not portable
to another build.

| native routine | RVA | observed contract |
| --- | ---: | --- |
| `World::UpdateEntities` | `0x0D8540` | owner-thread entry; walks `World+0x2DC4`, then prepares wind emitters |
| `World::InternalUpdateEntities` | `0x0D85D0` | owner-thread multi-pass update; mutates `World+0x4F0/0x4F8`, pending item arrays and global simulation queues |
| helper called by both | `0x0D8450` | calls the world vtable update slot (`+0xD0`) and performs script-variable cleanup/list mutation |
| `World::UpdateEntity(Entity*)` | `0x0E1160` | tests `Entity+0x18`, calls `DirtyFlags(0x20000000)`, then `Entity::Update` |
| `Entity::Update` | `0x094DD0` | follows the `Entity+0x80` parent chain and calls `Entity::r_Update` when flags permit |
| `Entity::r_Update(Matrix43 const*)` | `0x094A00` | computes parent/local products, calls `ISetMatrix`, then visual/physics callbacks and `UpdateBBox` |
| `Entity::ISetMatrix(Matrix43 const&)` | `0x092C60` | writes the 48-byte world matrix at `Entity+0x44`; clamps translation to the retail constants and updates the normalized flag |
| `Entity::UpdateBBox` | `0x093C60` | mutates broadphase/visual bounds; remains on the owner thread |

`World::InternalUpdateEntities` is not a worker boundary: it contains virtual
callbacks, script-event records, `MemoryManager::ReAlloc`, global queues and
parent-chain traversal.  Moving that loop would duplicate or reorder observable
side effects.  Capture/Compute/Commit therefore ends before the native entity
objects: the existing `TKOM_UpdateEntityTransformsBatch` operates on caller-
owned Matrix43 snapshots only.

The former matrix-only shortcut is retired. Between the call at 0x094C3F
and UpdateBBox at 0x094CEC, virtual callbacks can change the shape even
when the matrix and hierarchy match. Commands 28–31 retain their ABI.
Creating a scheduler installs no entity detours.

The experimental `--render-pack` path uses the static MeshObjectInstance
slot 0x39F748 (original 0x178720). A by-value key covers the four rows
of three floats, local bounds and MXCSR. Flag 0x80 still uses the original
translation path. Animated instances use their own vtable. The snapshot
API instead accepts three rows of four floats and needs an explicit
conversion before it could consume native matrices.

The entity visibility call at 0x0E9D22 consumes Entity+0x2C bounds after
the native frame-stamp check. The replacement reuses the same center and
half-extents across both frusta. Plane masks and rejection order remain
observable. The retail implementation at 0x0EC170 stays available.
