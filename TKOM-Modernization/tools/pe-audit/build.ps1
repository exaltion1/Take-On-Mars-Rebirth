$ErrorActionPreference = 'Stop'
$project = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$vsRoot = 'C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC'
$kits = 'C:\Program Files (x86)\Windows Kits\10'
if (-not (Test-Path -LiteralPath $vsRoot)) { throw "MSVC tools not found: $vsRoot" }
$msvc = Get-ChildItem -LiteralPath $vsRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty FullName
$sdkRoot = Join-Path $kits 'Include'
$sdk = Get-ChildItem -LiteralPath $sdkRoot -Directory | Sort-Object { [version]$_.Name } -Descending | Select-Object -First 1 -ExpandProperty Name
$cl = Join-Path $msvc 'bin\Hostx64\x64\cl.exe'
if (-not (Test-Path -LiteralPath $cl)) { throw "MSVC x64 compiler not found: $cl" }
$env:INCLUDE = "$msvc\include;$kits\Include\$sdk\ucrt;$kits\Include\$sdk\shared;$kits\Include\$sdk\um;$kits\Include\$sdk\winrt"
$env:LIB = "$msvc\lib\x64;$kits\Lib\$sdk\ucrt\x64;$kits\Lib\$sdk\um\x64"
$env:PATH = "$msvc\bin\Hostx64\x64;$kits\bin\$sdk\x64;$env:PATH"
$src = Join-Path $project 'tools\pe-audit\pe_audit.cpp'
$out = Join-Path $project 'builds\pe-audit.exe'
$obj = Join-Path $project 'builds\pe_audit.obj'
& $cl /nologo /std:c++17 /EHsc /O2 /W4 "/Fe:$out" "/Fo:$obj" $src
exit $LASTEXITCODE
