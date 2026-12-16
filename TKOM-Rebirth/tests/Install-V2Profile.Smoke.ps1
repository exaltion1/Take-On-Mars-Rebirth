$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$workRoot = Join-Path ([IO.Path]::GetTempPath()) ('TKOM-Rebirth-Profile-Smoke-' + [guid]::NewGuid().ToString('N'))
$createdWorkRoot = $false

function Assert($condition, [string]$message) {
    if (-not $condition) { throw $message }
}

function Invoke-Installer([string]$installer, [string]$bundleRoot, [string]$localRoot, [switch]$Restore) {
    $arguments = @(
        '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass',
        '-File', $installer, '-GameDirectory', $bundleRoot,
        '-SteamLocalDirectory', $localRoot
    )
    if ($Restore) { $arguments += '-Restore' }
    & (Join-Path $PSHOME 'powershell.exe') @arguments
    if ($LASTEXITCODE -ne 0) { throw "Installer smoke invocation failed with exit code $LASTEXITCODE." }
}

try {
    New-Item -ItemType Directory -Path $workRoot | Out-Null
    $createdWorkRoot = $true
    $bundleRoot = Join-Path $workRoot 'bundle'
    $localRoot = Join-Path $workRoot 'steam-local'
    $profileRoot = Join-Path $localRoot 'TestProfile'
    New-Item -ItemType Directory -Path $bundleRoot | Out-Null
    New-Item -ItemType Directory -Force -Path $profileRoot | Out-Null

    Copy-Item -LiteralPath (Join-Path $PSScriptRoot '..\Install-V2Profile.ps1') `
        -Destination (Join-Path $bundleRoot 'Install-V2Profile.ps1')
    foreach ($entry in @(
        @{ Id = '2464570565'; Type = 'mod' },
        @{ Id = '2464631627'; Type = 'addon' }
    )) {
        $source = Join-Path $bundleRoot $entry.Id
        New-Item -ItemType Directory -Path $source | Out-Null
        [IO.File]::WriteAllText((Join-Path $source 'addon.xml'),
            ('<?xml version="1.0"?><{0} title="Smoke fixture" />' -f $entry.Type))
    }

    $settings = '<?xml version="1.0"?><config><misc profile="TestProfile" /></config>'
    [IO.File]::WriteAllText((Join-Path $localRoot 'ccsettings.xml'), $settings)
    $originalOptions = @'
<?xml version="1.0"?>
<Options>
  <Addons>
    <Addon name="knightsleepers v106 mp v20_76561197987851901" enabled="1" />
    <Addon name="knightsleepers addon v109_76561197987851901" enabled="1" />
    <Addon name="unrelated_addon" enabled="1" />
  </Addons>
</Options>
'@
    $optionsPath = Join-Path $profileRoot 'options.xml'
    [IO.File]::WriteAllText($optionsPath, $originalOptions)
    $originalBytes = [IO.File]::ReadAllBytes($optionsPath)

    $installer = Join-Path $bundleRoot 'Install-V2Profile.ps1'
    Invoke-Installer $installer $bundleRoot $localRoot

    [xml]$installed = Get-Content -Raw -LiteralPath $optionsPath
    $addons = $installed.SelectNodes('/Options/Addons/Addon')
    $states = @{}
    foreach ($addon in $addons) { $states[$addon.GetAttribute('name')] = $addon.GetAttribute('enabled') }
    Assert ($states['knightsleepers v106 mp v20_76561197987851901'] -eq '0') 'Original Workshop mod was not disabled.'
    Assert ($states['knightsleepers addon v109_76561197987851901'] -eq '0') 'Original Workshop addon was not disabled.'
    Assert ($states['rebirth_v2_exalbor'] -eq '1') 'Rebirth mod was not enabled.'
    Assert ($states['rebirth_v2_addonpack'] -eq '1') 'Rebirth addon pack was not enabled.'
    Assert ($states['unrelated_addon'] -eq '1') 'Unrelated profile setting was changed.'

    $backupPath = "$optionsPath.rebirth-v2-original"
    Assert (Test-Path -LiteralPath $backupPath -PathType Leaf) 'Original profile backup was not created.'
    Assert ([Convert]::ToBase64String([IO.File]::ReadAllBytes($backupPath)) -eq
        [Convert]::ToBase64String($originalBytes)) 'Profile backup does not match the original bytes.'
    Assert (Test-Path -LiteralPath (Join-Path $localRoot 'addonpacks\rebirth_v2_exalbor\addon.xml')) 'Rebirth mod was not staged.'
    Assert (Test-Path -LiteralPath (Join-Path $localRoot 'addonpacks\rebirth_v2_addonpack\addon.xml')) 'Rebirth addon pack was not staged.'

    Invoke-Installer $installer $bundleRoot $localRoot
    Assert ([Convert]::ToBase64String([IO.File]::ReadAllBytes($backupPath)) -eq
        [Convert]::ToBase64String($originalBytes)) 'Repeated installation replaced the original backup.'

    Invoke-Installer $installer $bundleRoot $localRoot -Restore
    Assert ([Convert]::ToBase64String([IO.File]::ReadAllBytes($optionsPath)) -eq
        [Convert]::ToBase64String($originalBytes)) 'Restore did not recover the exact original profile bytes.'
    Assert (Test-Path -LiteralPath (Join-Path $localRoot 'addonpacks\rebirth_v2_exalbor\addon.xml')) `
        'Restore unexpectedly removed the staged mod files.'
    Write-Output 'PASS: isolated Rebirth profile install, idempotent backup, and exact-byte restore.'
} finally {
    if ($createdWorkRoot -and (Test-Path -LiteralPath $workRoot -PathType Container)) {
        Remove-Item -LiteralPath $workRoot -Recurse -Force
    }
}
