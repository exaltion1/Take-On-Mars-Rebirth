param([string]$OutputTag = '')
$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$toolRoot = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
$msvc = Get-ChildItem -LiteralPath $toolRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdkRoot = Join-Path $kits 'Include'
$sdk = Get-ChildItem -LiteralPath $sdkRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
$compilerDir = Join-Path $msvc 'bin\Hostx64\x86'
$cl = Join-Path $compilerDir 'cl.exe'
if (-not (Test-Path -LiteralPath $cl)) { throw "MSVC x86 compiler not found: $cl" }
$env:INCLUDE = "$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\shared;$kits\Include\$sdk\um;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\x86;$kits\Lib\$sdk\ucrt\x86;$kits\Lib\$sdk\um\x86"
$env:PATH = "$compilerDir;$kits\bin\$sdk\x86;$env:PATH"
$buildName = if ([string]::IsNullOrWhiteSpace($OutputTag)) { 'integration' } else { "integration\$OutputTag" }
$buildDir = Join-Path $projectRoot "builds\$buildName"
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
$exe = Join-Path $buildDir 'TKOMAttach.exe'
$obj = Join-Path $buildDir 'TKOMAttach.obj'
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT "/Fo:$obj" "/Fe:$exe" (Join-Path $PSScriptRoot 'TKOMAttach.cpp') Advapi32.lib
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Built $exe"
