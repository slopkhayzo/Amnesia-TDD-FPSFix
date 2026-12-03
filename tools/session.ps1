<#
.SYNOPSIS
    Test sessions for AmnesiaTDD.FPSFix: record a route once, replay it unattended.

.DESCRIPTION
    record  The game starts; load any save yourself (Load Game or Continue), or pass
            -Save latest / -Save <file> to have it continued from the menu. From the end
            of the load the plugin records the simulation's input per tick and keeps a
            copy of the loaded save as <Name>.sav, which playback continues from. F9
            marks a moment, F11 stops; then quit the game. Writes
            research\recordings\<Name>.atddrec and .sav
    play    Replays research\recordings\<Name>.atddrec from the save it was recorded
            from, unattended, and quits. Compares the camera with the recording.
    idle    Continues a save, stands still for -Seconds, quits (frame-time baselines).
    free    Normal play with this session's options (build, -EarlyPresent, -TargetFps):
            nothing is recorded or replayed, saves you make are kept, the frame trace
            goes to the run folder.

    Every run goes through the shared queue as an atomic job (the script submits itself
    unless -InQueue is given) and keeps its output in research\runs\<time>-<action>-<name>:
    frames.csv (one row per frame), track.csv, the plugin log of the session, overlay.ini.
    The game's settings files and the profile's saves are put back as they were.

.EXAMPLE
    tools\session.ps1 play -Name storage1 -Install
    tools\session.ps1 idle -Name storage -Seconds 60 -EarlyPresent
#>
param(
    [Parameter(Mandatory = $true, Position = 0)][ValidateSet('record', 'play', 'idle', 'free')]
    [string]$Action,
    [string]$Name = 'session',
    [ValidateSet('steam', 'gog')][string]$Game = 'steam',
    [string]$Save = '',                # 'choose' (record default: load it in the game),
                                       # 'latest' (idle default), or a save file name
    [int]$Seconds = 60,                # idle length; record limit (default 30 min for record)
    [switch]$EarlyPresent,
    [int]$TargetFps = 0,               # frame limiter (PresentationLimiter); 0 = off
    [switch]$NoFrameTrace,
    [string]$Set = '',                 # 'Section.Key=Value;Section.Key=Value' overlay overrides
    [string]$GameEnv = '',             # 'NAME=VALUE;NAME=VALUE' for the game process only
    [switch]$Install,                  # use build\bin's ASI for this session, then restore
    [int]$TimeoutMinutes = 0,
    [switch]$InQueue,
    [switch]$NoWait
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$queue = 'D:\Githubs\_agents\queue_executor\queue.ps1'

if ($Action -eq 'record' -and -not $PSBoundParameters.ContainsKey('Seconds')) { $Seconds = 1800 }
if (-not $Save) { $Save = if ($Action -eq 'record') { 'choose' } else { 'latest' } }
if ($Save -eq 'choose' -and $Action -ne 'record') { throw "-Save choose is for record sessions." }
if ($TimeoutMinutes -le 0) {
    $TimeoutMinutes = switch ($Action) {
        'record' { [Math]::Ceiling($Seconds / 60) + 20 }
        'free' { 240 }
        default { [Math]::Ceiling($Seconds / 60) + 8 }
    }
}
$free = $Action -eq 'free'

if (-not $InQueue) {
    # Re-run this script as one atomic queue job: it launches the game and measures timing.
    $forward = @()
    foreach ($key in $PSBoundParameters.Keys) {
        if ($key -in @('InQueue', 'NoWait')) { continue }
        $value = $PSBoundParameters[$key]
        if ($value -is [switch]) { if ($value.IsPresent) { $forward += "-$key" } }
        elseif ($key -eq 'Action') { $forward = @($value) + $forward }
        else { $forward += "-$key"; $forward += "'" + ($value.ToString() -replace "'", "''") + "'" }
    }
    $command = "& '$PSCommandPath' " + ($forward -join ' ') + ' -InQueue'
    $submitArgs = @{
        Name = "AmnesiaTDD session: $Action $Name"
        Owner = 'Amnesia-TDD-FPSFix'
        Atomic = $true
        Command = $command
        WorkingDirectory = $repo
        TimeoutMinutes = $TimeoutMinutes + 2
    }
    $output = & $queue submit @submitArgs
    $output | Write-Output
    $id = ($output | Where-Object { $_ -match '^id=' }) -replace '^id=', ''
    if ($NoWait -or -not $id) { return }
    & $queue wait -Id $id -Tail 80
    exit $LASTEXITCODE
}

# ---------------------------------------------------------------- inside the job
$gameDir = if ($Game -eq 'steam') {
    'D:\Program Files\Games\Steam\steamapps\common\Amnesia The Dark Descent'
} else {
    'D:\Program Files\Games\GOG\Amnesia - The Dark Descent'
}
$exe = Join-Path $gameDir 'Amnesia.exe'
$asi = Join-Path $gameDir 'AmnesiaTDD.FPSFix.asi'
$pluginLog = Join-Path $gameDir 'AmnesiaTDD.FPSFix.log'
$documents = [Environment]::GetFolderPath('MyDocuments')
$mainDir = Join-Path $documents 'Amnesia\Main'
$recordingsDir = Join-Path $repo 'research\recordings'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$runDir = Join-Path $repo "research\runs\$stamp-$Action-$Name"
New-Item -ItemType Directory -Force -Path $runDir, $recordingsDir | Out-Null

function Say([string]$text) { Write-Output ("[{0}] {1}" -f (Get-Date -Format 'HH:mm:ss'), $text) }

if (Get-Process -Name 'Amnesia', 'Amnesia_NoSteam' -ErrorAction SilentlyContinue) {
    Say 'An Amnesia process is already running; not starting another.'
    exit 3
}
if (-not (Test-Path $asi) -and -not $Install) {
    Say "The plugin is not installed in $gameDir (use -Install)."
    exit 3
}

# The profile: the folder under Main with the newest save.
$profileDir = Get-ChildItem $mainDir -Directory |
    Sort-Object { (Get-ChildItem $_.FullName -Filter '*.sav' -File | Measure-Object LastWriteTime -Maximum).Maximum } -Descending |
    Select-Object -First 1
if (-not $profileDir) { Say "No Amnesia profile under $mainDir."; exit 3 }
$profileDir = $profileDir.FullName
Say "Profile: $profileDir"

$recording = Join-Path $recordingsDir "$Name.atddrec"
$recordingSave = Join-Path $recordingsDir "$Name.sav"

# --- back up what the game rewrites, and what we change
$backupDir = Join-Path $runDir 'backup'
New-Item -ItemType Directory -Force -Path $backupDir | Out-Null
$settingsFiles = @(
    (Join-Path $mainDir 'main_settings.cfg'),
    (Join-Path $profileDir 'user_settings.cfg'),
    (Join-Path $profileDir 'user_keys.cfg')
) | Where-Object { Test-Path $_ }
$i = 0
$settingsBackups = foreach ($file in $settingsFiles) {
    $copy = Join-Path $backupDir ("{0}-{1}" -f $i, (Split-Path $file -Leaf)); $i++
    Copy-Item $file $copy -Force
    [pscustomobject]@{ Original = $file; Copy = $copy }
}
# Session saves left behind by an interrupted run (they show as "invalid save
# file syntax" in the game's load list).
Get-ChildItem $profileDir -Filter 'zz_session_*.sav' -File | Remove-Item -Force
$savesBefore = @(Get-ChildItem $profileDir -Filter '*.sav' -File | ForEach-Object Name)
$profilesBefore = @(Get-ChildItem $mainDir -Directory | ForEach-Object Name)
$asiBackup = $null
$sessionSave = $null
$exitCode = 0

try {
    # The game starts without a profile; Continue falls back to DefaultProfileName.
    if (-not $free) {
        $mainSettings = Join-Path $mainDir 'main_settings.cfg'
        $profileName = Split-Path $profileDir -Leaf
        $text = [IO.File]::ReadAllText($mainSettings)
        $patched = [regex]::Replace($text, 'DefaultProfileName="[^"]*"', "DefaultProfileName=`"$profileName`"")
        if ($patched -eq $text -and $text -notmatch "DefaultProfileName=`"$([regex]::Escape($profileName))`"") {
            throw "main_settings.cfg has no DefaultProfileName to point at the profile."
        }
        [IO.File]::WriteAllText($mainSettings, $patched)
    }

    # --- a new recording replaces an older one of the same name (kept in the backup)
    if ($Action -eq 'record') {
        foreach ($old in @($recording, $recordingSave)) {
            if (Test-Path $old) { Move-Item $old (Join-Path $backupDir (Split-Path $old -Leaf)) -Force }
        }
    }

    # --- the save the session continues: it must be the newest in the profile
    $source = $null
    switch ($Action) {
        'free' { }
        'play' {
            if (-not (Test-Path $recording) -or -not (Test-Path $recordingSave)) {
                throw "Recording $Name not found in $recordingsDir (needs .atddrec and .sav)."
            }
            $source = $recordingSave
        }
        default {
            if ($Save -ne 'choose') {
                $source = if ($Save -eq 'latest') {
                    (Get-ChildItem $profileDir -Filter '*.sav' -File | Sort-Object LastWriteTime -Descending | Select-Object -First 1).FullName
                } else { Join-Path $profileDir $Save }
                if (-not $source -or -not (Test-Path $source)) { throw "Save not found: $Save" }
            }
        }
    }
    if ($source) {
        $sessionSave = Join-Path $profileDir "zz_session_$Name.sav"
        Copy-Item $source $sessionSave -Force
        (Get-Item $sessionSave).LastWriteTime = Get-Date
        Say "Continuing from: $(Split-Path $source -Leaf)"
    } elseif ($Action -eq 'record') {
        Say 'Load the save to record from in the game (Load Game or Continue).'
    }

    # --- the plugin build for this session
    if ($Install) {
        $built = Join-Path $repo 'build\bin\AmnesiaTDD.FPSFix.asi'
        if (-not (Test-Path $built)) { throw "No build at $built." }
        if (Test-Path $asi) {
            $asiBackup = Join-Path $backupDir 'AmnesiaTDD.FPSFix.asi'
            Copy-Item $asi $asiBackup -Force
        }
        Copy-Item $built $asi -Force
        $ini = Join-Path $gameDir 'AmnesiaTDD.FPSFix.ini'
        if (-not (Test-Path $ini)) { Copy-Item (Join-Path $repo 'config\AmnesiaTDD.FPSFix.ini') $ini }
        Say 'Installed the build for this session.'
    }

    # --- overlay INI: session settings on top of the installed INI
    $overlay = [ordered]@{}
    function Put([string]$section, [string]$key, [string]$value) {
        if (-not $overlay.Contains($section)) { $overlay[$section] = [ordered]@{} }
        $overlay[$section][$key] = $value
    }
    if ($free) {
        Put 'Telemetry' 'FrameTracePath' (Join-Path $runDir 'frames.csv')
    } else {
        Put 'Session' 'Mode' $Action
        Put 'Session' 'OutputDir' $runDir
        if ($Action -ne 'idle') { Put 'Session' 'Recording' $recording }
        Put 'Session' 'Seconds' "$Seconds"
        if (-not $source) { Put 'Session' 'AutoLoad' 'false' }
    }
    Put 'Telemetry' 'FrameTrace' ($(if ($NoFrameTrace) { 'false' } else { 'true' }))
    # Off unless asked for (on by default since 1.1.0), so recordings and A/B
    # runs keep their meaning; -Set RenderThread.Enabled=true... turns it on.
    Put 'Experimental' 'EarlyPresent' ($(if ($EarlyPresent) { 'true' } else { 'false' }))
    Put 'RenderThread' 'Enabled' 'false'
    Put 'RenderThread' 'Overlap' 'false'
    if ($TargetFps -gt 0) {
        Put 'Features' 'PresentationLimiter' 'true'
        Put 'Timing' 'TargetFPS' "$TargetFps"
    }
    foreach ($item in ($Set -split ';' | Where-Object { $_.Trim() })) {
        if ($item -notmatch '^\s*([^.=]+)\.([^=]+)=(.*)$') { throw "Bad -Set item: $item" }
        Put $Matches[1].Trim() $Matches[2].Trim() $Matches[3].Trim()
    }
    $overlayPath = Join-Path $runDir 'overlay.ini'
    $lines = foreach ($section in $overlay.Keys) {
        "[$section]"
        foreach ($key in $overlay[$section].Keys) { "$key = $($overlay[$section][$key])" }
        ''
    }
    Set-Content -Path $overlayPath -Value $lines -Encoding Unicode

    # --- run the game
    $logStart = if (Test-Path $pluginLog) { (Get-Item $pluginLog).Length } else { 0 }
    $env:AMNESIATDD_FPSFIX_OVERLAY = $overlayPath
    $gameEnvNames = @()
    foreach ($item in ($GameEnv -split ';' | Where-Object { $_.Trim() })) {
        if ($item -notmatch '^\s*([^=]+)=(.*)$') { throw "Bad -GameEnv item: $item" }
        Set-Item -Path "Env:$($Matches[1].Trim())" -Value $Matches[2]
        $gameEnvNames += $Matches[1].Trim()
        Say "Game environment: $($Matches[1].Trim())=$($Matches[2])"
    }
    Say "Starting $exe ($Action $Name)"
    $process = Start-Process -FilePath $exe -WorkingDirectory $gameDir -PassThru
    $env:AMNESIATDD_FPSFIX_OVERLAY = $null
    foreach ($name in $gameEnvNames) { Remove-Item -Path "Env:$name" -ErrorAction SilentlyContinue }
    if (-not $process.WaitForExit($TimeoutMinutes * 60 * 1000)) {
        Say "The game did not quit within $TimeoutMinutes minutes; ending it."
        Stop-Process -Id $process.Id -Force
        $process.WaitForExit(10000) | Out-Null
    }
    $exitCode = $process.ExitCode
    if ($exitCode -ne 0) {
        Say ("The game ended abnormally: exit code {0} (0x{0:X8})" -f $exitCode)
    } else {
        Say 'Game exited normally.'
    }

    # --- keep this session's part of the plugin log
    if (Test-Path $pluginLog) {
        $stream = [IO.File]::Open($pluginLog, 'Open', 'Read', 'ReadWrite')
        try {
            [void]$stream.Seek($logStart, 'Begin')
            $text = (New-Object IO.StreamReader($stream)).ReadToEnd()
        } finally { $stream.Dispose() }
        Set-Content -Path (Join-Path $runDir 'plugin.log') -Value $text -Encoding UTF8
        Write-Output '--- plugin log: session lines ---'
        $text -split "`r?`n" | Where-Object { $_ -match 'Session:|Fail-closed|failed|error|Frame trace|Early present|EarlyPresent' } |
            Select-Object -First 60 | Write-Output
    }
} finally {
    # --- put everything back
    foreach ($backup in $settingsBackups) { Copy-Item $backup.Copy $backup.Original -Force }
    if ($sessionSave -and (Test-Path $sessionSave)) { Remove-Item $sessionSave -Force }
    if (-not $free) {
        $savesAfter = @(Get-ChildItem $profileDir -Filter '*.sav' -File | ForEach-Object Name)
        foreach ($new in ($savesAfter | Where-Object { $_ -notin $savesBefore })) {
            Remove-Item (Join-Path $profileDir $new) -Force
        }
        foreach ($new in (Get-ChildItem $mainDir -Directory | Where-Object { $_.Name -notin $profilesBefore })) {
            Remove-Item $new.FullName -Recurse -Force
            Say "Removed the profile folder the game created: $($new.Name)"
        }
    }
    if ($Install) {
        if ($asiBackup) { Copy-Item $asiBackup $asi -Force } else { Remove-Item $asi -Force -ErrorAction SilentlyContinue }
    }
    if ($free) {
        Say 'Settings and the installed plugin are as before; your saves are kept.'
    } else {
        Say 'Settings, saves and the installed plugin are as before.'
    }
}

$frames = Join-Path $runDir 'frames.csv'
if (Test-Path $frames) {
    Write-Output '--- frame analysis ---'
    & python -I (Join-Path $repo 'tools\analyze_frames.py') $frames
}
Say "Output: $runDir"
if ($Action -eq 'record') {
    if (Test-Path $recording) { Say "Recording: $recording" } else { Say 'No recording was written (was a save loaded?).' }
    if (Test-Path $recordingSave) { Say "Save kept for playback: $recordingSave" }
    elseif (Test-Path $recording) { Say 'WARNING: the loaded save was not kept; playback of this recording is not possible.'; exit 5 }
}
$log = Join-Path $runDir 'plugin.log'
if ((Test-Path $log) -and (Select-String -Path $log -Pattern 'Fail-closed|Hook initialization failed' -Quiet)) { exit 2 }
if ($exitCode -ne 0) { exit 4 }
exit 0
