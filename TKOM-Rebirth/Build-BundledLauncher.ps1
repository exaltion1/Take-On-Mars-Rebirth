param([string]$OutputTag = 'official', [string]$TestedRuntimeSha256)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\TKOM-Modernization')).Path
$output = Join-Path $repo "builds\launcher\$OutputTag"
$launcher = Join-Path $output 'TKOM-Rebirth.exe'
$archive = Join-Path $output 'rebirth-mods.zip'
if ((Test-Path -LiteralPath $launcher) -or (Test-Path -LiteralPath $archive)) {
    throw 'Bundle already exists. Move its files before rebuilding.'
}

$source = Join-Path $PSScriptRoot 'workshop-source'
New-Item -ItemType Directory -Force $output | Out-Null
$runtimeTag = "$OutputTag-runtime"
$runtime = Join-Path $repo "builds\x86\$runtimeTag"
$attach = Join-Path $repo "builds\integration\$runtimeTag"
$hud = Join-Path $repo "builds\hud\$runtimeTag"
$moduleManifest = Join-Path $output 'modules-v7.json'
$distributionReadme = Join-Path $output 'README-V7.txt'
$manifest = @'
{
  "version": 7,
  "modules": [
    { "id": "rebirth-addons", "state": "supported", "default": true, "activation": "reversible profile installer" },
    { "id": "tkomcore", "state": "experimental-runtime", "default": true, "activation": "default after exact-build validation" },
    { "id": "native-scheduler", "state": "experimental-runtime", "default": true, "requires": ["tkomcore"] },
    { "id": "render-pack", "state": "experimental-runtime", "default": true, "requires": ["tkomcore"], "activation": "default or --render-pack", "paths": ["World::IsVisible", "MeshObjectInstance::ComputeWorldBoundBox", "MatVertexLitPerpixDX9::BeginInstanced", "MatVertexLitPerpixDX9::RenderInstances", "MatTreeDX9"] },
    { "id": "vm-batching", "state": "experimental-runtime", "default": true, "requires": ["tkomcore"] },
    { "id": "bullet-maintenance", "state": "experimental-runtime", "default": true, "requires": ["tkomcore"] },
    { "id": "bullet-simd-rows", "state": "experimental-runtime", "default": true, "activation": "default or --physics", "requires": ["tkomcore"], "fallback": "original iteration for connected or small batches" },
    { "id": "bullet-island-lookup", "state": "experimental-runtime", "default": true, "requires": ["tkomcore"], "activation": "default or --physics", "fallback": "original processIsland" },
    { "id": "opaque-gather", "state": "unavailable-unsafe-hook", "default": false, "available": false, "requires": ["tkomcore"], "passes": [7] },
    { "id": "hud", "state": "supported", "default": true },
    { "id": "worker64", "state": "development", "default": false, "available": false },
    { "id": "d3d9-state-cache", "state": "diagnostic-only", "default": false }
  ]
}
'@
[IO.File]::WriteAllText($moduleManifest, $manifest, [Text.UTF8Encoding]::new($false))
$readme = @'
Take On Mars: Rebirth V7

Start TKOM-Rebirth.exe. The launcher installs/selects the supported Rebirth add-ons
through its reversible profile installer, then starts the game and HUD.

Run TKOM-Rebirth.exe --modules to view detected module state.
Experimental runtime options (exact-build validation required):
  --multicore       native pipeline-sort routing
  --vm-batching     integer and scalar floating-point VM batching
  --physics         Bullet broadphase, island lookup and disjoint SIMD constraint rows
  --render-pack     experimental visibility, static mesh bounds and instancing and depth/shadow material reuse
  --aggressive      VM, native sort and Bullet including island lookup. Add --render-pack for rendering.
  --opaque-gather   unavailable; launcher refuses this option before starting

Opaque Gather cannot be activated until its detour installation and restoration
are made safe. Use --multicore alone to request the separate experimental sort.
Double-click loads TKOMCore with --aggressive --render-pack --hud after compatibility checks. An explicit module selection replaces this default. Use --no-hud to hide only the HUD, or --classic to skip the runtime and HUD. The HUD is bound
to the PID launched by this launcher, and exits when that game process exits.

Opaque Gather is unavailable, including its diagnostics, and its reordering also
requires a proven pass-order contract. Worker64 is not included. Original Steam
executables, engine DLLs, archives and save files are not patched by the package.
Runtime activation logs are written beside the launcher under logs\.
The inactive Gather code retains diagnostic counters for future use; none are
produced by this bundle. An earlier furniture-heavy test fell back for every
observed list. Worker use, renderer consumption, visual equivalence and
performance gains remain unverified. The order cache is not a geometry cache.
Offline preparation classifies snapshot chunks on workers, merges group
summaries on the caller, then scatters records on workers; it is not active
in the game.
'@
[IO.File]::WriteAllText($distributionReadme, $readme, [Text.UTF8Encoding]::new($false))
$coreBuild = Join-Path $repo 'engine\TKOMCore\build.ps1'
if ($TestedRuntimeSha256) {
    $runtimeFile = Join-Path $runtime 'TKOMCore.dll'
    if ($TestedRuntimeSha256 -notmatch '^[A-Fa-f0-9]{64}$' -or
        (Get-FileHash -LiteralPath $runtimeFile).Hash -ne $TestedRuntimeSha256 -or
        (Get-Content -Raw -LiteralPath (Join-Path $runtime 'TKOMCore.sha256')).Trim() -ne $TestedRuntimeSha256) {
        throw 'Tested runtime SHA-256 mismatch'
    }
} else {
    & powershell -NoProfile -ExecutionPolicy Bypass -File $coreBuild -Architecture x86 -OutputTag $runtimeTag -RunNativeEngineTests
    if ($LASTEXITCODE -ne 0) { throw 'TKOMCore x86 build or offline tests failed' }
}
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'integration\build.ps1') -OutputTag $runtimeTag
if ($LASTEXITCODE -ne 0) { throw 'Runtime helper compilation failed' }
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'hud\build.ps1') -OutputTag $runtimeTag
if ($LASTEXITCODE -ne 0) { throw 'Rebirth HUD compilation failed' }
$systemTar = Join-Path ([Environment]::SystemDirectory) 'tar.exe'
$tarArgs = @('-a', '-cf', $archive, '-C', $source, '2464570565', '2464631627',
    '-C', $PSScriptRoot, 'Install-V2Profile.ps1', '-C', $runtime, 'TKOMCore.dll',
    '-C', $runtime, 'TKOMCore.sha256',
    '-C', $attach, 'TKOMAttach.exe', '-C', $hud, 'TKOM-Rebirth-HUD.exe',
    '-C', $output, 'modules-v7.json', '-C', $output, 'README-V7.txt')
& $systemTar @tarArgs
if ($LASTEXITCODE) { throw 'Mod archive creation failed' }

& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'launcher\build.ps1') -OutputTag $OutputTag
if ($LASTEXITCODE) { throw 'Launcher compilation failed' }

$zip = [IO.File]::OpenRead($archive)
$exe = [IO.File]::Open($launcher, 'Append')
try {
    $zip.CopyTo($exe)
    $exe.Write([BitConverter]::GetBytes([long]$zip.Length), 0, 8)
    $marker = [Text.Encoding]::ASCII.GetBytes('TKOMMOD7')
    $exe.Write($marker, 0, $marker.Length)
} finally {
    $zip.Dispose()
    $exe.Dispose()
}
$verified = [IO.File]::OpenRead($launcher)
try {
    $verified.Seek(-16, [IO.SeekOrigin]::End) | Out-Null
    $sizeBytes = New-Object byte[] 8
    $markerBytes = New-Object byte[] 8
    if ($verified.Read($sizeBytes, 0, 8) -ne 8 -or $verified.Read($markerBytes, 0, 8) -ne 8 -or
        [Text.Encoding]::ASCII.GetString($markerBytes) -ne 'TKOMMOD7' -or
        [BitConverter]::ToInt64($sizeBytes, 0) -ne (Get-Item -LiteralPath $archive).Length) {
        throw 'Verification du bundle V7 echouee.'
    }
} finally {
    $verified.Dispose()
}
Remove-Item -LiteralPath $archive -Force
$object = Join-Path $output 'TKOM-Rebirth.obj'
if (Test-Path -LiteralPath $object) { Remove-Item -LiteralPath $object -Force }
Write-Output $launcher
