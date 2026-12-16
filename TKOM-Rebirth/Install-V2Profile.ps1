param(
    [Parameter(Mandatory)][string]$GameDirectory,
    [string]$SteamLocalDirectory,
    [switch]$Restore
)
$ErrorActionPreference = 'Stop'

function Get-ManifestDigest([string]$path) {
    $stream = [IO.File]::OpenRead($path)
    try {
        $sha256 = [Security.Cryptography.SHA256]::Create()
        try { [Convert]::ToBase64String($sha256.ComputeHash($stream)) }
        finally { $sha256.Dispose() }
    } finally { $stream.Dispose() }
}

if (!$SteamLocalDirectory) {
    $game = Get-Item -LiteralPath $GameDirectory
    $steam = $game.Parent.Parent.Parent
    if ($steam -and !(Test-Path -LiteralPath (Join-Path $steam.FullName 'userdata'))) {
        $steamPath = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -Name SteamPath).SteamPath
        $steam = Get-Item -LiteralPath $steamPath
    }
    $roots = @(Get-ChildItem (Join-Path $steam.FullName 'userdata') -Directory | ForEach-Object {
        $local = Join-Path $_.FullName '244030\local'
        if (Test-Path -LiteralPath (Join-Path $local 'ccsettings.xml')) { $local }
    })
    if ($roots.Count -ne 1) { throw 'Impossible de determiner un profil Steam unique pour Take On Mars.' }
    $SteamLocalDirectory = $roots[0]
}

$localRoot = (Resolve-Path -LiteralPath $SteamLocalDirectory).Path
[xml]$settings = Get-Content -Raw -LiteralPath (Join-Path $localRoot 'ccsettings.xml')
$profileName = [string]$settings.config.misc.profile
if (!$profileName -or $profileName -in '.', '..' -or
    $profileName.IndexOfAny([IO.Path]::GetInvalidFileNameChars()) -ge 0) {
    throw 'Profil Take On Mars invalide.'
}
$optionsPath = Join-Path (Join-Path $localRoot $profileName) 'options.xml'
$backupPath = "$optionsPath.rebirth-v2-original"
$entries = @(
    @{ Workshop = '2464570565'; Local = 'rebirth_v2_exalbor'; Original = 'knightsleepers v106 mp v20_76561197987851901'; Type = 'mod' },
    @{ Workshop = '2464631627'; Local = 'rebirth_v2_addonpack'; Original = 'knightsleepers addon v109_76561197987851901'; Type = 'addon' }
)

function Replace-ProfileFileAtomically([string]$temporary, [string]$destination) {
    $replaceBackup = "$destination.rebirth-v2-replace-$([guid]::NewGuid().ToString('N')).tmp"
    try {
        [IO.File]::Replace($temporary, $destination, $replaceBackup)
    } finally {
        if (Test-Path -LiteralPath $temporary -PathType Leaf) {
            Remove-Item -LiteralPath $temporary -Force
        }
        if (Test-Path -LiteralPath $replaceBackup -PathType Leaf) {
            Remove-Item -LiteralPath $replaceBackup -Force
        }
    }
}

if ($Restore) {
    if (!(Test-Path -LiteralPath $backupPath -PathType Leaf)) { throw 'Sauvegarde du profil Rebirth V2 introuvable.' }
    $temporary = "$optionsPath.rebirth-v2-$([guid]::NewGuid().ToString('N')).tmp"
    try {
        [IO.File]::Copy($backupPath, $temporary)
        Replace-ProfileFileAtomically $temporary $optionsPath
    } finally {
        if (Test-Path -LiteralPath $temporary -PathType Leaf) {
            Remove-Item -LiteralPath $temporary -Force
        }
    }
    Write-Output 'Profil precedent restaure.'
    exit 0
}

$options = New-Object System.Xml.XmlDocument
$options.PreserveWhitespace = $true
$options.Load($optionsPath)
$addons = $options.SelectSingleNode('/Options/Addons')
$profileChanged = !$addons
if (!$addons) {
    if ($options.DocumentElement.Name -cne 'Options') { throw 'Format options.xml inattendu.' }
    $addons = $options.DocumentElement.AppendChild($options.CreateElement('Addons'))
}

$addonpacks = Join-Path $localRoot 'addonpacks'
[void][IO.Directory]::CreateDirectory($addonpacks)
foreach ($entry in $entries) {
    $source = Join-Path $PSScriptRoot $entry.Workshop
    $target = Join-Path $addonpacks $entry.Local
    $manifestPath = Join-Path $source 'addon.xml'
    [xml]$manifest = Get-Content -Raw -LiteralPath $manifestPath
    if ($manifest.DocumentElement.Name -cne $entry.Type) { throw "Type de mod inattendu : $source" }
    if (Test-Path -LiteralPath (Join-Path $addonpacks ($entry.Local + '.pak'))) {
        throw "Un paquet du meme nom existe deja : $target.pak"
    }
    if (Test-Path -LiteralPath $target) {
        $existingManifest = Join-Path $target 'addon.xml'
        if (!(Test-Path -LiteralPath $existingManifest -PathType Leaf) -or
            (Get-ManifestDigest $existingManifest) -cne (Get-ManifestDigest $manifestPath)) {
            throw "Une autre version existe deja : $target"
        }
    } else {
        $stage = Join-Path $localRoot ('rebirth-v2-stage-' + [guid]::NewGuid().ToString('N'))
        Copy-Item -LiteralPath $source -Destination $stage -Recurse
        [IO.Directory]::Move($stage, $target)
    }

    $selected = $null
    foreach ($node in $addons.SelectNodes('Addon')) {
        if ($node.GetAttribute('name') -eq $entry.Original -and $node.GetAttribute('enabled') -ne '0') {
            $node.SetAttribute('enabled', '0')
            $profileChanged = $true
        }
        if ($node.GetAttribute('name') -eq $entry.Local) { $selected = $node }
    }
    if (!$selected) {
        $selected = $addons.AppendChild($options.CreateElement('Addon'))
        $selected.SetAttribute('name', $entry.Local)
    }
    if ($selected.GetAttribute('enabled') -ne '1') {
        $selected.SetAttribute('enabled', '1')
        $profileChanged = $true
    }
}

if (!$profileChanged) {
    Write-Output 'Les deux modules Rebirth sont deja selectionnes.'
    exit 0
}
if (!(Test-Path -LiteralPath $backupPath)) { [IO.File]::Copy($optionsPath, $backupPath) }
$temporary = "$optionsPath.rebirth-v2-$([guid]::NewGuid().ToString('N')).tmp"
try {
    $options.Save($temporary)
    Replace-ProfileFileAtomically $temporary $optionsPath
} finally {
    if (Test-Path -LiteralPath $temporary -PathType Leaf) {
        Remove-Item -LiteralPath $temporary -Force
    }
}
Write-Output 'Rebirth V2 et son Addon Mod Pack selectionnes dans le profil.'
