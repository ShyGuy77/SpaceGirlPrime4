# MP4ReCOMP Emergency Rollback (REL-01E)
# Pure Windows PowerShell 5.1 recovery tool with ZERO dependency on mp4recomp.exe or bundled Python.
# Restores the verified previous runtime AND its paired compatible game library (prepare/build/lasgame-id1-rt-o1.dll)
# from prepare/rollback/previous/ after a failed or power-interrupted update.
# Never deletes or overwrites save/, larecomp.ini, cache/, fonts/, mods/, screenshots/, prepare/game/, or DLAA files.

param(
    [Parameter(Mandatory = $true)]
    [string]$InstallDir,
    [int]$WaitPid = 0,
    [switch]$Quiet,
    [switch]$Relaunch
)

$ErrorActionPreference = 'Stop'

function Write-Log {
    param([string]$Message)
    $ts = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    $line = "[$ts] [emergency-rollback] $Message"
    if (-not $Quiet) { Write-Host $line }
    try {
        $statusDir = Join-Path $InstallDir 'prepare\status'
        if (-not (Test-Path -LiteralPath $statusDir)) {
            New-Item -ItemType Directory -Force -Path $statusDir | Out-Null
        }
        Add-Content -LiteralPath (Join-Path $statusDir 'update.log') -Value $line -Encoding UTF8
    } catch {
        # Best-effort logging only
    }
}

function Is-SafeRelPath {
    param([string]$Rel)
    if ([string]::IsNullOrWhiteSpace($Rel)) { return $false }
    if ($Rel.StartsWith('/') -or $Rel.StartsWith('\') -or $Rel -match '^[A-Za-z]:') { return $false }
    $parts = $Rel -split '[/\\]'
    foreach ($p in $parts) {
        if ($p -eq '' -or $p -eq '.' -or $p -eq '..') { return $false }
    }
    return $true
}

function Is-SacredUserPath {
    param([string]$Rel)
    $n = ($Rel -replace '\\', '/').ToLowerInvariant()
    if ($n -eq 'larecomp.ini' -or $n -eq 'mp4_ngx_bridge.dll' -or $n -eq 'nvngx_dlss.dll' -or
        $n -eq 'license-nvidia-rtx-sdks.txt' -or $n -eq 'prepare/status/dlaa-acceptance.json') {
        return $true
    }
    foreach ($prefix in @('save/', 'cache/', 'fonts/', 'mods/', 'screenshots/', 'textures/', 'prepare/game/')) {
        if ($n.StartsWith($prefix)) { return $true }
    }
    return $false
}

function Write-Utf8NoBom {
    param([string]$Path, [string]$Text)
    $enc = New-Object System.Text.UTF8Encoding($false)
    [System.IO.File]::WriteAllText($Path, $Text, $enc)
}

function Get-Sha256Lower {
    param([string]$Path)
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}

function Copy-VerifiedAtomic {
    param(
        [string]$Src,
        [string]$Dst,
        [string]$ExpectedSha
    )
    $parent = Split-Path -Parent $Dst
    if (-not (Test-Path -LiteralPath $parent)) {
        New-Item -ItemType Directory -Force -Path $parent | Out-Null
    }
    $tmp = "$Dst.mp4rb.pending"
    Copy-Item -LiteralPath $Src -Destination $tmp -Force
    $actual = Get-Sha256Lower $tmp
    if ($actual -ne $ExpectedSha) {
        Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        throw "Verification failed while restoring $Dst (expected $ExpectedSha, got $actual)"
    }
    $moved = $false
    for ($i = 0; $i -lt 20; $i++) {
        try {
            if (Test-Path -LiteralPath $Dst) {
                Remove-Item -LiteralPath $Dst -Force
            }
            Move-Item -LiteralPath $tmp -Destination $Dst -Force
            $moved = $true
            break
        } catch {
            Start-Sleep -Milliseconds 150
        }
    }
    if (-not $moved) {
        Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue
        throw "Could not replace $Dst (file may be locked by a running process)."
    }
}

$InstallDir = (Resolve-Path -LiteralPath $InstallDir).Path.TrimEnd('\', '/')
Write-Log "Starting emergency rollback for installation: $InstallDir"

if ($WaitPid -gt 0) {
    Write-Log "Waiting for process $WaitPid to exit..."
    $deadline = (Get-Date).AddSeconds(15)
    while ((Get-Date) -lt $deadline) {
        if (-not (Get-Process -Id $WaitPid -ErrorAction SilentlyContinue)) { break }
        Start-Sleep -Milliseconds 150
    }
}

# Refuse if mp4recomp.exe inside this install folder is still running
$exePath = Join-Path $InstallDir 'mp4recomp.exe'
$running = Get-Process -Name 'mp4recomp' -ErrorAction SilentlyContinue | Where-Object {
    try { $_.Path -and ($_.Path -ieq $exePath) } catch { $false }
}
if ($running) {
    Write-Log "ERROR: mp4recomp.exe is still running from this folder. Close it first and re-run ROLLBACK.cmd."
    exit 2
}

$rbRoot = Join-Path $InstallDir 'prepare\rollback\previous'
$rbManifestPath = Join-Path $rbRoot 'rollback-manifest.json'
if (-not (Test-Path -LiteralPath $rbManifestPath)) {
    Write-Log "ERROR: No rollback snapshot found at prepare\rollback\previous\rollback-manifest.json."
    exit 3
}

$manifest = Get-Content -LiteralPath $rbManifestPath -Raw -Encoding UTF8 | ConvertFrom-Json
if (-not $manifest -or $manifest.schema -lt 1) {
    Write-Log "ERROR: Invalid rollback-manifest.json."
    exit 4
}

# Step 1: Verify EVERY file in the rollback snapshot BEFORE modifying any live file
Write-Log "Verifying rollback snapshot integrity (previous version: $($manifest.previous_version))..."
$filesList = @($manifest.files)
foreach ($entry in $filesList) {
    if (-not (Is-SafeRelPath $entry.path)) {
        Write-Log "ERROR: Unsafe path in rollback manifest: $($entry.path)"
        exit 5
    }
    $src = Join-Path (Join-Path $rbRoot 'files') ($entry.path -replace '/', '\')
    if (-not (Test-Path -LiteralPath $src)) {
        Write-Log "ERROR: Missing rollback file: $($entry.path)"
        exit 5
    }
    $got = Get-Sha256Lower $src
    if ($got -ne $entry.sha256.ToLowerInvariant()) {
        Write-Log "ERROR: Rollback snapshot file damaged: $($entry.path)"
        exit 5
    }
}

$gamelibList = @()
if ($manifest.PSObject.Properties.Name -contains 'gamelib_files' -and $manifest.gamelib_files) {
    $gamelibList = @($manifest.gamelib_files)
}
foreach ($entry in $gamelibList) {
    if (-not (Is-SafeRelPath $entry.backup_rel) -or -not (Is-SafeRelPath $entry.target_rel)) {
        Write-Log "ERROR: Unsafe gamelib path in rollback manifest."
        exit 5
    }
    $src = Join-Path (Join-Path $rbRoot 'gamelib') ($entry.backup_rel -replace '/', '\')
    if (-not (Test-Path -LiteralPath $src)) {
        Write-Log "ERROR: Missing rollback game library file: $($entry.backup_rel)"
        exit 5
    }
    $got = Get-Sha256Lower $src
    if ($got -ne $entry.sha256.ToLowerInvariant()) {
        Write-Log "ERROR: Rollback game library file damaged: $($entry.backup_rel)"
        exit 5
    }
}
Write-Log "Rollback snapshot verified ($($filesList.Count) runtime file(s), $($gamelibList.Count) paired game-library file(s))."

# Step 2: Restore runtime files
foreach ($entry in $filesList) {
    if (Is-SacredUserPath $entry.path) { continue }
    $src = Join-Path (Join-Path $rbRoot 'files') ($entry.path -replace '/', '\')
    $dst = Join-Path $InstallDir ($entry.path -replace '/', '\')
    Copy-VerifiedAtomic -Src $src -Dst $dst -ExpectedSha $entry.sha256.ToLowerInvariant()
}

# Step 3: Remove files that were added only by the newer update (never sacred user data)
$addedList = @()
if ($manifest.PSObject.Properties.Name -contains 'added_files' -and $manifest.added_files) {
    $addedList = @($manifest.added_files)
}
foreach ($rel in $addedList) {
    if (-not (Is-SafeRelPath $rel) -or (Is-SacredUserPath $rel)) { continue }
    $normRel = ($rel -replace '\\', '/').ToLowerInvariant()
    if ($normRel -eq 'rollback.cmd' -or $normRel -eq 'tools/emergency-rollback.ps1') { continue }
    $target = Join-Path $InstallDir ($rel -replace '/', '\')
    if (Test-Path -LiteralPath $target -PathType Leaf) {
        Remove-Item -LiteralPath $target -Force -ErrorAction SilentlyContinue
    }
}

# Step 4: Restore paired compatible game library (DLL + .id + .build.json + mp4-game.txt)
$restoredDllRel = $null
foreach ($entry in $gamelibList) {
    $src = Join-Path (Join-Path $rbRoot 'gamelib') ($entry.backup_rel -replace '/', '\')
    $dst = Join-Path $InstallDir ($entry.target_rel -replace '/', '\')
    Copy-VerifiedAtomic -Src $src -Dst $dst -ExpectedSha $entry.sha256.ToLowerInvariant()
    if ($entry.target_rel -like '*.dll') { $restoredDllRel = $entry.target_rel }
}
$canonGame = Join-Path $InstallDir 'prepare\game'
if ($restoredDllRel -and (Test-Path -LiteralPath (Join-Path $canonGame 'exefs\main')) -and (Test-Path -LiteralPath (Join-Path $canonGame 'romfs.bin'))) {
    $prevLayout = 2
    if ($manifest.PSObject.Properties.Name -contains 'previous_layout_version' -and $manifest.previous_layout_version) {
        $prevLayout = [int]$manifest.previous_layout_version
    }
    $ptrOut = Join-Path $InstallDir 'mp4-game.txt'
    if ($prevLayout -le 1) {
        $dllFull = Join-Path $InstallDir ($restoredDllRel -replace '/', '\')
        Write-Utf8NoBom -Path $ptrOut -Text ("$canonGame`n$dllFull`n")
    } else {
        Write-Utf8NoBom -Path $ptrOut -Text ("prepare/game`n$restoredDllRel`n")
    }
}

# Step 5: Clean staging leftovers, clear post-update rebuild flag if pairing restored, update journal & state
$stagingDir = Join-Path $InstallDir 'prepare\updates\staging'
if (Test-Path -LiteralPath $stagingDir) {
    Remove-Item -LiteralPath $stagingDir -Recurse -Force -ErrorAction SilentlyContinue
}
$rebuildFlag = Join-Path $InstallDir 'prepare\status\post-update-rebuild.json'
if (Test-Path -LiteralPath $rebuildFlag) {
    Remove-Item -LiteralPath $rebuildFlag -Force -ErrorAction SilentlyContinue
}

$nowUtc = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
$journalObj = [ordered]@{
    schema      = 1
    phase       = 'RECOVERED_BY_EMERGENCY_ROLLBACK'
    updated_utc = $nowUtc
    restored_version = $manifest.previous_version
    restored_gamelib_identity = $manifest.previous_gamelib_identity
    gamelib_files_restored = $gamelibList.Count
}
$stateObj = [ordered]@{
    schema         = 1
    action         = 'emergency_rollback'
    status         = 'OK'
    to_version     = $manifest.previous_version
    gamelib_restored = ($gamelibList.Count -gt 0)
    notice_pending = $true
    message        = "Recovered previous version ($($manifest.previous_version)) via emergency rollback. Saves and settings were preserved."
    updated_utc    = $nowUtc
}
$statusDir = Join-Path $InstallDir 'prepare\status'
if (-not (Test-Path -LiteralPath $statusDir)) {
    New-Item -ItemType Directory -Force -Path $statusDir | Out-Null
}
Write-Utf8NoBom -Path (Join-Path $statusDir 'update-journal.json') -Text (($journalObj | ConvertTo-Json -Depth 4) + "`n")
Write-Utf8NoBom -Path (Join-Path $statusDir 'update-state.json') -Text (($stateObj | ConvertTo-Json -Depth 4) + "`n")

Write-Log "Emergency rollback succeeded. Restored $($manifest.previous_version) ($($filesList.Count) runtime + $($gamelibList.Count) gamelib files). User data preserved."

if ($Relaunch -and (Test-Path -LiteralPath $exePath)) {
    Start-Process -FilePath $exePath -WorkingDirectory $InstallDir
}
exit 0
