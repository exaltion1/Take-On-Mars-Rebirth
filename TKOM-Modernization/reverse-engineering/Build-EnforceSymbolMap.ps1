param(
    [string]$DevJson = './enforce3.dll.binkeep.json',
    [string]$RetailJson = './enforce3_ltcg.dll.binkeep.json',
    [string]$DevPe = (Join-Path $PSScriptRoot '..\..\Enforce3.dll'),
    [string]$RetailPe = (Join-Path $PSScriptRoot '..\..\Enforce3_ltcg.dll'),
    [string]$OutputPath = (Join-Path $PSScriptRoot '..\research\enforce-symbol-map.csv'),
    [string]$RzBin = 'rz-bin'
)
$ErrorActionPreference = 'Stop'

function Read-Binkeep([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { throw "Binkeep JSON not found: $Path" }
    Get-Content -LiteralPath $Path -Raw | ConvertFrom-Json
}

function Get-ImageBase($Json) {
    foreach ($fact in $Json.facts) {
        if ($fact.Count -ge 2 -and $fact[0] -eq 'Image base') {
            return [Convert]::ToUInt64(([string]$fact[1] -replace '^0x',''), 16)
        }
    }
    throw "Image base missing from Binkeep facts for $($Json.name)"
}

function Read-PeExports([string]$Path, [string]$Tool) {
    if (-not (Test-Path -LiteralPath $Path)) { throw "PE file not found: $Path" }
    $result = & $Tool -Ej $Path 2>&1
    if ($LASTEXITCODE -ne 0) { throw "rz-bin failed for $Path ($LASTEXITCODE): $result" }
    $parsed = ($result -join "`n") | ConvertFrom-Json
    if (-not $parsed.exports) { throw "rz-bin returned no exports for $Path" }
    return ,$parsed.exports
}

function Add-ExportMap($Target, $Exports, [UInt64]$ImageBase, [string]$Label) {
    foreach ($item in $Exports) {
        $key = [string]$item.realname
        if ([string]::IsNullOrEmpty($key)) { throw "Export without decorated/raw name in $Label" }
        $va = [UInt64]$item.vaddr
        if ($va -lt $ImageBase) { throw "Export VA precedes image base in $Label`: $key" }
        $entry = [pscustomobject]@{
            Decorated = $key
            Demangled = [string]$item.demname
            RVA = ('0x{0:X8}' -f ($va - $ImageBase))
            VA = ('0x{0:X8}' -f $va)
            Ordinal = [int]$item.ordinal
            Type = [string]$item.type
        }
        if (-not $Target.ContainsKey($key)) { $Target[$key] = [System.Collections.ArrayList]::new() }
        [void]$Target[$key].Add($entry)
    }
}

$dev = Read-Binkeep $DevJson
$retail = Read-Binkeep $RetailJson
foreach ($pair in @(@($DevJson,$DevPe,$dev), @($RetailJson,$RetailPe,$retail))) {
    $jsonPath = [string]$pair[0]
    $pePath = [string]$pair[1]
    $metadata = $pair[2]
    $actual = (Get-FileHash -LiteralPath $pePath -Algorithm SHA256).Hash.ToLowerInvariant()
    $expected = ([string]$metadata.sha256).ToLowerInvariant()
    if ($actual -ne $expected) { throw "SHA-256 mismatch for $pePath (JSON $expected, file $actual)" }
}

$devBase = Get-ImageBase $dev
$retailBase = Get-ImageBase $retail
$devPeExports = Read-PeExports $DevPe $RzBin
$retailPeExports = Read-PeExports $RetailPe $RzBin
$devNames = @($dev.exports | ForEach-Object { [string]$_ })
$retailNames = @($retail.exports | ForEach-Object { [string]$_ })
if ($devNames.Count -ne $devPeExports.Count -or $retailNames.Count -ne $retailPeExports.Count) {
    throw "Binkeep/Rizin export count mismatch: DEV $($devNames.Count)/$($devPeExports.Count), RETAIL $($retailNames.Count)/$($retailPeExports.Count)"
}

$devMap = @{}
$retailMap = @{}
Add-ExportMap $devMap $devPeExports $devBase 'DEV'
Add-ExportMap $retailMap $retailPeExports $retailBase 'RETAIL'
foreach ($name in $devNames) { if (-not $devMap.ContainsKey($name)) { throw "DEV Binkeep name absent from PE export table: $name" } }
foreach ($name in $retailNames) { if (-not $retailMap.ContainsKey($name)) { throw "RETAIL Binkeep name absent from PE export table: $name" } }

$devFunctionSizes = @{}
foreach ($func in $dev.functions.list) {
    if (-not [string]::IsNullOrEmpty([string]$func.name)) {
        $va = [Convert]::ToUInt64(([string]$func.va -replace '^0x',''), 16)
        $devFunctionSizes[('0x{0:X8}' -f ($va - $devBase))] = [UInt64]$func.size
    }
}
$retailAliases = @{}
foreach ($group in $retailMap.Values) { foreach ($entry in $group) {
    if (-not $retailAliases.ContainsKey($entry.RVA)) { $retailAliases[$entry.RVA] = [System.Collections.Generic.List[string]]::new() }
    $retailAliases[$entry.RVA].Add($entry.Decorated)
} }
$devAliases = @{}
foreach ($group in $devMap.Values) { foreach ($entry in $group) {
    if (-not $devAliases.ContainsKey($entry.RVA)) { $devAliases[$entry.RVA] = 0 }
    $devAliases[$entry.RVA]++
} }

$rows = foreach ($name in $devMap.Keys) {
  $devGroup = @(); foreach ($record in $devMap[$name]) { $devGroup += $record }
  $retailGroup = @(); if ($retailMap.ContainsKey($name)) { foreach ($record in $retailMap[$name]) { $retailGroup += $record } }
  for ($i = 0; $i -lt $devGroup.Count; $i++) {
    $d = $devGroup[$i]
    $r = if ($i -lt $retailGroup.Count) { $retailGroup[$i] } else { $null }
    $ambiguous = ($devGroup.Count -gt 1 -or $retailGroup.Count -gt 1)
    $status = if ($null -eq $r) { 'DEV_ONLY' } elseif ($ambiguous) { 'AMBIGUOUS_DUPLICATE_NAME' } elseif ($d.RVA -eq $r.RVA) { 'SAME_RVA' } else { 'MOVED' }
    $fold = if ($null -ne $r -and $retailAliases[$r.RVA].Count -gt 1) { 'SHARED_RETAIL_RVA_CANDIDATE' } else { '' }
    $signature = if ($null -ne $r -and -not [string]::IsNullOrWhiteSpace($r.Demangled)) { $r.Demangled } else { $d.Demangled }
    $rvaDelta = if ($null -ne $r) { [Int64]([Convert]::ToUInt64($r.RVA.Substring(2),16) - [Convert]::ToUInt64($d.RVA.Substring(2),16)) } else { $null }
    [pscustomobject]@{
        DecoratedName = $name
        Occurrence = $i + 1
        Signature = $signature
        DevRVA = $d.RVA
        RetailRVA = if ($null -ne $r) { $r.RVA } else { '' }
        DevVA = $d.VA
        RetailVA = if ($null -ne $r) { $r.VA } else { '' }
        DevOrdinal = $d.Ordinal
        RetailOrdinal = if ($null -ne $r) { $r.Ordinal } else { '' }
        DevFunctionSize = if ($devFunctionSizes.ContainsKey($d.RVA)) { $devFunctionSizes[$d.RVA] } else { '' }
        DevType = $d.Type
        RetailType = if ($null -ne $r) { $r.Type } else { '' }
        RvaDelta = $rvaDelta
        Mapping = $status
        RetailAddressAliasCount = if ($null -ne $r) { $retailAliases[$r.RVA].Count } else { '' }
        RetailAddressAliasCandidate = $fold
        DevAddressAliasCount = $devAliases[$d.RVA]
    }
  }
}

$parent = Split-Path -Parent $OutputPath
New-Item -ItemType Directory -Force -Path $parent | Out-Null
$rows | Export-Csv -LiteralPath $OutputPath -NoTypeInformation -Encoding UTF8
$common = @($retailNames | Sort-Object -Unique).Count
$same = @($rows | Where-Object { $_.Mapping -eq 'SAME_RVA' }).Count
$moved = @($rows | Where-Object { $_.Mapping -eq 'MOVED' }).Count
$foldedNames = @($rows | Where-Object { $_.RetailAddressAliasCount -gt 1 }).Count
Write-Output "Verified SHA-256: DEV $($dev.sha256); RETAIL $($retail.sha256)"
Write-Output "PE exports: DEV $($devPeExports.Count); RETAIL $($retailPeExports.Count); retail exports mapped by exact decorated name $($retailMap.Values | Measure-Object -Sum Count | Select-Object -ExpandProperty Sum); DEV-only names $(@(($devNames | Sort-Object -Unique) | Where-Object { -not $retailMap.ContainsKey($_) }).Count)"
Write-Output "Same RVA $same; moved RVA $moved; exports at shared retail RVAs $foldedNames (candidate aliases only, not proof of LTCG folding)"
Write-Output "Wrote $($rows.Count) rows: $([IO.Path]::GetFullPath($OutputPath))"
