# Take On Mars: Direct3D 12 feasibility (initial audit)

Status: static string/import evidence only. No render loop has been captured and no
D3D12 compatibility is claimed.

## Confirmed (read-only PE scan, 2026-12-14)

| Binary | Graphics evidence |
|---|---|
| `Enforce3_ltcg.dll` (retail), `Enforce3.dll` (dev) | `d3d9.dll`, a single `Direct3DCreate9` reference, `d3dx9_41.dll`, `D3DXCompileShader`, shader profiles `vs_2_0 vs_3_0 ps_2_0 ps_3_0` |
| `TKOM.exe`, `TKOM_dev.exe` | only `d3dx9_41.dll` |

Consequences:
- The renderer is Direct3D 9 and lives in Enforce, not in the exe.
- The only entry point from `d3d9.dll` is `Direct3DCreate9`; everything else is COM
  vtable traffic (`IDirect3D9`, `IDirect3DDevice9`, resources), so it can be
  intercepted at that single seam.
- Shaders are HLSL compiled at runtime through the local `d3dx9_41.dll`
  (Shader Model 2.0/3.0 DXBC). A D3D12 path must translate SM2/3 bytecode.
- The game directory has no `d3d9.dll`, so a proxy would be a new file, not a change
  to an existing one.

## Options (ordered by feasibility)

1. **Microsoft D3D9On12** (`Direct3DCreate9On12`, exported by the system `d3d9.dll`).
   Redirect `Direct3DCreate9` to it with an in-memory IAT patch applied through
   `TKOMAttach` (exact-match, reversible), or a separately installable, removable
   proxy. Lowest effort; no performance guarantee and a known feature subset.
2. **Own translation layer** (D3D9 → D3D12, as in dxvk/d3d9on12-style projects):
   large, needs full state/shader coverage. Only if option 1 is insufficient.
3. **Renderer rewrite inside Enforce**: rejected for now; requires full source-level
   reconstruction of the renderer.

## Open questions that gate any live work

- Capture the real device creation (adapter, `D3DPRESENT_PARAMETERS`, swapchain,
  backbuffer format, multisampling, windowed or fullscreen).
- Fixed-function use versus shader use, D3DX usage beyond `D3DXCompileShader`
  (fonts, textures, matrices, effects).
- Render targets and formats, `StretchRect`/`GetRenderTargetData` readbacks (D3D9On12
  weak points), dynamic vertex/index buffer locking patterns, draw-call counts per frame.
- Font/UI path and `Present`/`Reset` handling (device-lost behaviour).

## Plan

1. Offline: build a `TKOMGraphics` layer with a D3D9 call-capture shim (logs device
   creation, per-frame state and draw counts, no behaviour change) and tests.
2. Menu-only live capture through opt-in, exact-match, reversible `Direct3DCreate9`
   interception. Verify hashes before and after.
3. Evaluate D3D9On12 against the captured calls; record unsupported calls.
4. Mission validation only on a copy of a save, and only after step 3 is clean.

Safety: no Steam file is modified; every live step is opt-in with a removal path.
