$ErrorActionPreference = 'Stop'
foreach ($relative in @('engine\TKOMCore','launcher','hud','integration')) {
    $file = Join-Path $PSScriptRoot "TKOM-Modernization\$relative\build.ps1"
    $options = @('-OutputTag','source-test')
    if ($relative -eq 'engine\TKOMCore') { $options += @('-Architecture','x86') }
    & powershell -NoProfile -ExecutionPolicy Bypass -File $file @options
    if ($LASTEXITCODE -ne 0) { throw "Build failed for $relative ($LASTEXITCODE)" }
}
