param([string]$OutputTag = '')
$ErrorActionPreference = 'Stop'
$projectRoot = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$toolRoot = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
$msvc = Get-ChildItem -LiteralPath $toolRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdk = Get-ChildItem -LiteralPath (Join-Path $kits 'Include') -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
$compilerDir = Join-Path $msvc 'bin\Hostx64\x86'
$cl = Join-Path $compilerDir 'cl.exe'
if (-not (Test-Path -LiteralPath $cl)) { throw "MSVC x86 compiler not found: $cl" }
$env:INCLUDE = "$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\shared;$kits\Include\$sdk\um;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\x86;$kits\Lib\$sdk\ucrt\x86;$kits\Lib\$sdk\um\x86"
$env:PATH = "$compilerDir;$kits\bin\$sdk\x86;$env:PATH"
$buildName = if ([string]::IsNullOrWhiteSpace($OutputTag)) { 'graphics' } else { "graphics\$OutputTag" }
$buildDir = Join-Path $projectRoot "builds\$buildName"
New-Item -ItemType Directory -Force -Path $buildDir | Out-Null
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT /LD "/Fo:$buildDir\TKOMGfxCapture.obj" "/Fe:$buildDir\TKOMGfxCapture.dll" (Join-Path $PSScriptRoot 'TKOMGfxCapture.cpp') user32.lib
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $cl /nologo /std:c++17 /EHsc /O2 /W4 /MT "/Fo:$buildDir\TKOMGfxAttach.obj" "/Fe:$buildDir\TKOMGfxAttach.exe" (Join-Path $PSScriptRoot 'TKOMGfxAttach.cpp') Advapi32.lib
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Set-Content -LiteralPath (Join-Path $buildDir 'selftest.cpp') -Value @'
#include <windows.h>
#include <stdio.h>
int main(int, char** argv) {
    HMODULE m = LoadLibraryA(argv[1]);
    if (!m) return 1000;
    DWORD (WINAPI *t)(LPVOID) = (DWORD (WINAPI*)(LPVOID))GetProcAddress(m, "TKOMGfx_SelfTest");
    DWORD r = t ? t(0) : 1001;
    printf("SelfTest result %lu\n", r);
    return (int)r;
}
'@
& $cl /nologo /EHsc /O2 /MT "/Fo:$buildDir\selftest.obj" "/Fe:$buildDir\TKOMGfxSelfTest.exe" "$buildDir\selftest.cpp"
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Built $buildDir"
