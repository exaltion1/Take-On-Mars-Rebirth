param([string]$OutputTag='rebirth')
$ErrorActionPreference='Stop'
$root=(Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$msvc=(Get-ChildItem 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC' -Directory | Sort-Object Name -Descending | Select-Object -First 1).FullName
$sdk=(Get-ChildItem 'C:\Program Files (x86)\Windows Kits\10\Include' -Directory | Sort-Object Name -Descending | Select-Object -First 1).Name
$env:INCLUDE="$msvc\include;C:\Program Files (x86)\Windows Kits\10\Include\$sdk\ucrt;C:\Program Files (x86)\Windows Kits\10\Include\$sdk\shared;C:\Program Files (x86)\Windows Kits\10\Include\$sdk\um"
$env:LIB="$msvc\lib\x64;C:\Program Files (x86)\Windows Kits\10\Lib\$sdk\ucrt\x64;C:\Program Files (x86)\Windows Kits\10\Lib\$sdk\um\x64"
$cl=Join-Path $msvc 'bin\Hostx64\x64\cl.exe'; $out=Join-Path $root "builds\launcher\$OutputTag"; New-Item -ItemType Directory -Force $out | Out-Null
& $cl /nologo /std:c++17 /O2 /W4 /EHsc /MT "/Fo:$(Join-Path $out 'TKOM-Rebirth.obj')" "/Fe:$(Join-Path $out 'TKOM-Rebirth.exe')" (Join-Path $PSScriptRoot 'TKOM-Rebirth.cpp') User32.lib
if($LASTEXITCODE){exit $LASTEXITCODE}; Write-Host "Built $(Join-Path $out 'TKOM-Rebirth.exe')"
