$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$toolRoot = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
$msvc = Get-ChildItem -LiteralPath $toolRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdkRoot = Join-Path $kits 'Include'
$sdk = Get-ChildItem -LiteralPath $sdkRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
$include = Join-Path $PSScriptRoot 'WorkerProtocol.h'
$workerDir = Join-Path $projectRoot 'builds\x64'
$hostDir = Join-Path $projectRoot 'builds\x86'
New-Item -ItemType Directory -Force -Path $workerDir,$hostDir | Out-Null

$compilerDir = Join-Path $msvc 'bin\Hostx64\x64'
$env:INCLUDE = "$PSScriptRoot;$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\shared;$kits\Include\$sdk\um;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\x64;$kits\Lib\$sdk\ucrt\x64;$kits\Lib\$sdk\um\x64"
$env:PATH = "$compilerDir;$kits\bin\$sdk\x64;$env:PATH"
$cl = Join-Path $compilerDir 'cl.exe'
$worker = Join-Path $workerDir 'TKOMWorker64.exe'
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /DUNICODE /D_UNICODE "/Fo:$workerDir\worker64.obj" "/Fe:$worker" (Join-Path $PSScriptRoot 'worker64.cpp')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$compilerDir = Join-Path $msvc 'bin\Hostx64\x86'
$env:INCLUDE = "$PSScriptRoot;$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\shared;$kits\Include\$sdk\um;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\x86;$kits\Lib\$sdk\ucrt\x86;$kits\Lib\$sdk\um\x86"
$env:PATH = "$compilerDir;$kits\bin\$sdk\x86;$env:PATH"
$cl = Join-Path $compilerDir 'cl.exe'
$hostTestExe = Join-Path $hostDir 'TKOMWorker64_tests.exe'
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /DUNICODE /D_UNICODE "/Fo:$hostDir\worker_host_tests.obj" "/Fe:$hostTestExe" (Join-Path $PSScriptRoot 'host_tests.cpp') Ole32.lib
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Push-Location $hostDir
try { & $hostTestExe; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE } }
finally { Pop-Location }
