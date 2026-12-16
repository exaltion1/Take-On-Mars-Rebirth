param(
    [ValidateSet('x86','x64')][string]$Architecture = 'x86',
    [string]$OutputTag = '',
    [switch]$RunNativeEngineTests,
    [switch]$RunGatherBenchmark
)
$ErrorActionPreference = 'Stop'
if ($RunGatherBenchmark -and $Architecture -ne 'x86') {
    throw 'The worker gather benchmark currently requires x86.'
}
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$toolRoot = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
$msvc = Get-ChildItem -LiteralPath $toolRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdkRoot = Join-Path $kits 'Include'
$sdk = Get-ChildItem -LiteralPath $sdkRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
$hostTarget = if ($Architecture -eq 'x86') { 'x86' } else { 'x64' }
$targetLib = $Architecture
$compilerDir = Join-Path $msvc "bin\Hostx64\$hostTarget"
$cl = Join-Path $compilerDir 'cl.exe'
if (-not (Test-Path -LiteralPath $cl)) { throw "MSVC compiler not found: $cl" }
$env:INCLUDE = "$PSScriptRoot\include;$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\shared;$kits\Include\$sdk\um;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\$targetLib;$kits\Lib\$sdk\ucrt\$targetLib;$kits\Lib\$sdk\um\$targetLib"
$env:PATH = "$compilerDir;$kits\bin\$sdk\$targetLib;$env:PATH"
$buildName = if ([string]::IsNullOrWhiteSpace($OutputTag)) { $Architecture } else { "$Architecture\$OutputTag" }
$buildDir = Join-Path $projectRoot "builds\$buildName"
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
$dll = Join-Path $buildDir 'TKOMCore.dll'
$source = Join-Path $PSScriptRoot 'src\TKOMCore.cpp'
$nativeSource = Join-Path $PSScriptRoot 'src\NativeOptimization.cpp'
$bulletSource = Join-Path $PSScriptRoot 'src\BulletCompat.cpp'
$coreObj = Join-Path $buildDir 'TKOMCore.obj'
$nativeObj = Join-Path $buildDir 'NativeOptimization.obj'
$bulletObj = Join-Path $buildDir 'BulletCompat.obj'
$bulletMaintenanceObj = Join-Path $buildDir 'BulletMaintenance.obj'
$bulletTransformObj = Join-Path $buildDir 'BulletTransformPatch.obj'
$bulletMtObj = Join-Path $buildDir 'BulletMtAdapter.obj'
$bulletBoundaryObj = Join-Path $buildDir 'BulletNativeBoundary.obj'
$rendererPackingObj = Join-Path $buildDir 'RendererInstancePacking.obj'
$spatialObj = Join-Path $buildDir 'SpatialReference.obj'
$vmControlObj = Join-Path $buildDir 'EnforceVmControl.obj'
$vmBlockObj = Join-Path $buildDir 'EnforceVmBlock.obj'
$vmFramesObj = Join-Path $buildDir 'EnforceVmFrames.obj'
$vmBatchObj = Join-Path $buildDir 'EnforceVmAddBatch.obj'
$pipelineSortObj = Join-Path $buildDir 'EnforcePipelineSortAdapter.obj'
$opaqueGatherObj = Join-Path $buildDir 'OpaqueBatchGather.obj'
$entityTransformObj = Join-Path $buildDir 'EntityTransformBatch.obj'
$link = Join-Path $compilerDir 'link.exe'
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$coreObj" $source
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$nativeObj" $nativeSource
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$bulletObj" $bulletSource
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$bulletMaintenanceObj" (Join-Path $PSScriptRoot 'src\BulletMaintenance.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$bulletTransformObj" (Join-Path $PSScriptRoot 'src\BulletTransformPatch.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$bulletMtObj" (Join-Path $PSScriptRoot 'src\BulletMtAdapter.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$bulletBoundaryObj" (Join-Path $PSScriptRoot 'src\BulletNativeBoundary.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$rendererPackingObj" (Join-Path $PSScriptRoot 'src\RendererInstancePacking.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$spatialObj" (Join-Path $PSScriptRoot 'src\SpatialReference.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$vmControlObj" (Join-Path $PSScriptRoot 'src\EnforceVmControl.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$vmBlockObj" (Join-Path $PSScriptRoot 'src\EnforceVmBlock.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$vmFramesObj" (Join-Path $PSScriptRoot 'src\EnforceVmFrames.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$vmBatchObj" (Join-Path $PSScriptRoot 'src\EnforceVmAddBatch.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$pipelineSortObj" (Join-Path $PSScriptRoot 'src\EnforcePipelineSortAdapter.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$opaqueGatherObj" (Join-Path $PSScriptRoot 'src\OpaqueBatchGather.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /c "/Fo:$entityTransformObj" (Join-Path $PSScriptRoot 'src\EntityTransformBatch.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Architecture -eq 'x86') {
    & $link /NOLOGO /DLL "/OUT:$dll" "/DEF:$(Join-Path $PSScriptRoot 'TKOMCore.x86.def')" $coreObj $nativeObj $bulletObj $bulletMaintenanceObj $bulletTransformObj $bulletMtObj $bulletBoundaryObj $rendererPackingObj $spatialObj $vmControlObj $vmBlockObj $vmFramesObj $vmBatchObj $pipelineSortObj $opaqueGatherObj $entityTransformObj Advapi32.lib
} else {
    & $link /NOLOGO /DLL "/OUT:$dll" $coreObj $nativeObj $bulletObj $bulletMaintenanceObj $bulletTransformObj $bulletMtObj $bulletBoundaryObj $rendererPackingObj $spatialObj $vmControlObj $vmBlockObj $vmFramesObj $vmBatchObj $pipelineSortObj $opaqueGatherObj $entityTransformObj Advapi32.lib
}
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$runtimeHash = (Get-FileHash -LiteralPath $dll -Algorithm SHA256).Hash.ToUpperInvariant()
[IO.File]::WriteAllText((Join-Path $buildDir 'TKOMCore.sha256'), $runtimeHash + [Environment]::NewLine,
    [Text.UTF8Encoding]::new($false))
if ($Architecture -eq 'x86') {
    $testExe = Join-Path $buildDir 'TKOMCore_tests.exe'
    $testObj = Join-Path $buildDir 'TKOMCore_tests.obj'
    $testSource = Join-Path $PSScriptRoot 'tests\TKOMCore_tests.cpp'
    $importLib = Join-Path $buildDir 'TKOMCore.lib'
    $gatherTestExe = Join-Path $buildDir 'OpaqueGather_tests.exe'
    $gatherTestObj = Join-Path $buildDir 'OpaqueGatherTest.obj'
    $gatherTestSource = Join-Path $PSScriptRoot 'tests\OpaqueGatherTest.cpp'
    & $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT "/Fo:$testObj" "/Fe:$testExe" $testSource $spatialObj $bulletMaintenanceObj $bulletTransformObj $rendererPackingObj $vmBlockObj $vmFramesObj $vmBatchObj $importLib
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    & $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /I $PSScriptRoot\src "/Fo:$gatherTestObj" "/Fe:$gatherTestExe" $gatherTestSource $opaqueGatherObj $importLib
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if ($RunGatherBenchmark) {
        $benchmarkExe = Join-Path $buildDir 'OpaqueGatherBenchmark.exe'
        & $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /I $PSScriptRoot\src "/Fo:$buildDir\OpaqueGatherBenchmark.obj" "/Fe:$benchmarkExe" (Join-Path $PSScriptRoot 'tests\OpaqueGatherBenchmark.cpp') $opaqueGatherObj $importLib
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
    $testArguments = @()
    if ($RunNativeEngineTests) {
        $gameRoot = Split-Path -Parent $projectRoot
        $expectedHashes = @{
            'TKOM.exe' = '893FAF34FF6EB988ABCE65A68DD956FF07F3D4438F07BCBC4212716750073355'
            'TKOM_dev.exe' = 'C89D7A8659E21A89549DC9D408794835A4972586FC84596D85458289CA9702AE'
            'Enforce3_ltcg.dll' = '7FE235873EBEDFE1C7EEA0FB82DED30AEE127F6E05C010B57899C10DB010731C'
            'Enforce3.dll' = '803CC812061EEBC9FEBF6A0C9A12A3333E1B4FE102CC472D99C8683537247A9F'
        }
        foreach ($fileName in $expectedHashes.Keys) {
            $filePath = Join-Path $gameRoot $fileName
            if (-not (Test-Path -LiteralPath $filePath -PathType Leaf)) {
                throw "Native test refused: required file is missing: $filePath"
            }
            $actualHash = (Get-FileHash -LiteralPath $filePath -Algorithm SHA256).Hash
            if ($actualHash -ne $expectedHashes[$fileName]) {
                throw "Native test refused: unexpected SHA-256 for $fileName ($actualHash)"
            }
        }
        $testArguments = @($gameRoot)
    } else {
        Write-Host 'Skipping tests that load installed Enforce DLLs. Use -RunNativeEngineTests only for the verified local build.'
    }
    Push-Location $buildDir
    $previousWorkerLog = $env:TKOM_WORKER_LOG_DIR
    try {
        $env:TKOM_WORKER_LOG_DIR = Join-Path $buildDir 'worker-logs'
        & $testExe @testArguments
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & $gatherTestExe
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        if ($RunGatherBenchmark) {
            & $benchmarkExe
            if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        }
    }
    finally {
        $env:TKOM_WORKER_LOG_DIR = $previousWorkerLog
        Pop-Location
    }
}
