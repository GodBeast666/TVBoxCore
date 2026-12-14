param(
    [string]$Device = "emulator-5568",
    [string]$BieCuiLeRoot = "$env:APPDATA\BieCuiLe\BieCuiLe",
    [string]$OutputRoot = "$env:LOCALAPPDATA\TVBoxCore\captures",
    [int]$SnapshotIntervalSeconds = 2,
    [int]$StatusIntervalSeconds = 5,
    [int]$DurationMinutes = 60,
    [switch]$Stop
)

$ErrorActionPreference = "Stop"
$activeSessionFile = Join-Path $OutputRoot "active-session.path"

if ($Stop) {
    if (-not (Test-Path -LiteralPath $activeSessionFile)) {
        Write-Output "No active capture session was found."
        exit 0
    }

    $activeSession = (Get-Content -Raw -LiteralPath $activeSessionFile).Trim()
    if (-not $activeSession) {
        Write-Output "No active capture session was found."
        exit 0
    }
    if (-not (Test-Path -LiteralPath $activeSession)) {
        Write-Output "The active session marker points to a missing directory."
        exit 1
    }

    Set-Content -LiteralPath (Join-Path $activeSession "stop.request") -Value ((Get-Date).ToString("o")) -Encoding UTF8
    Write-Output "Stop requested for $activeSession"
    exit 0
}

if ($SnapshotIntervalSeconds -lt 1 -or $StatusIntervalSeconds -lt 1 -or $DurationMinutes -lt 1) {
    throw "Intervals and duration must be positive integers."
}

if (-not (Test-Path -LiteralPath $BieCuiLeRoot -PathType Container)) {
    throw "BieCuiLe data directory not found: $BieCuiLeRoot"
}

New-Item -ItemType Directory -Path $OutputRoot -Force | Out-Null
$adbCandidates = @()
$platformTools = Join-Path $BieCuiLeRoot "environment_plugins\tvbox-android"
if (Test-Path -LiteralPath $platformTools) {
    $adbCandidates += Get-ChildItem -LiteralPath $platformTools -Filter adb.exe -File -Recurse -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending |
        ForEach-Object FullName
}
$pathAdb = Get-Command adb.exe -ErrorAction SilentlyContinue
if ($pathAdb) {
    $adbCandidates += $pathAdb.Source
}
$adbPath = $adbCandidates | Select-Object -First 1
if (-not $adbPath) {
    throw "adb.exe was not found in BieCuiLe's Android runtime or PATH."
}

$deviceList = & $adbPath devices 2>&1 | Out-String
$devicePattern = [regex]::Escape($Device) + "\s+device"
if ($LASTEXITCODE -ne 0 -or $deviceList -notmatch $devicePattern) {
    throw "ADB device '$Device' is not online. Check adb devices output."
}

$sessionName = "session-{0}-{1}" -f (Get-Date -Format "yyyyMMdd-HHmmss"), ([guid]::NewGuid().ToString("N").Substring(0, 8))
$sessionDirectory = Join-Path $OutputRoot $sessionName
$filesDirectory = Join-Path $sessionDirectory "files"
$screenDirectory = Join-Path $sessionDirectory "activity"
New-Item -ItemType Directory -Path $filesDirectory, $screenDirectory -Force | Out-Null
Set-Content -LiteralPath $activeSessionFile -Value $sessionDirectory -Encoding UTF8

$timelinePath = Join-Path $sessionDirectory "timeline.jsonl"
$manifestPath = Join-Path $sessionDirectory "manifest.jsonl"
$metadataPath = Join-Path $sessionDirectory "session.json"
$statusPath = Join-Path $sessionDirectory "status.json"
$networkPath = Join-Path $sessionDirectory "network.csv"
$logcatPath = Join-Path $sessionDirectory "logcat-live.txt"
$logcatErrorPath = Join-Path $sessionDirectory "logcat-stderr.txt"
$script:SnapshotSequence = 0
$script:FileState = @{}
$script:LastStatus = [DateTime]::MinValue
$script:LastActivitySnapshot = [DateTime]::MinValue
$script:LastNetworkSnapshot = [DateTime]::MinValue
$script:LogcatProcess = $null

function Write-Timeline {
    param([string]$Event, [hashtable]$Data = @{})
    $entry = [ordered]@{
        timestamp = (Get-Date).ToString("o")
        event = $Event
        data = $Data
    }
    Add-Content -LiteralPath $timelinePath -Value ($entry | ConvertTo-Json -Depth 8 -Compress) -Encoding UTF8
}

function Invoke-AdbCapture {
    param([string[]]$Arguments)
    $result = & $adbPath @Arguments 2>&1 | Out-String
    if ($LASTEXITCODE -ne 0) {
        throw "ADB command failed: $($Arguments -join ' ')"
    }
    return $result
}

function Get-CaptureFiles {
    $files = @()
    foreach ($name in @("libCachedImageData.json", "shared_preferences.json", "widget_storage.json", "tvbox-emulator-startup.log")) {
        $path = Join-Path $BieCuiLeRoot $name
        if (Test-Path -LiteralPath $path -PathType Leaf) {
            $files += Get-Item -LiteralPath $path
        }
    }
    foreach ($name in @("home_cache", "jars", "ratings", "widgets")) {
        $path = Join-Path $BieCuiLeRoot $name
        if (Test-Path -LiteralPath $path -PathType Container) {
            $files += Get-ChildItem -LiteralPath $path -File -Recurse -ErrorAction SilentlyContinue
        }
    }
    return $files
}

function Get-FileSha256 {
    param([string]$Path)
    $algorithm = [System.Security.Cryptography.SHA256]::Create()
    $stream = [System.IO.File]::OpenRead($Path)
    try {
        $hashBytes = $algorithm.ComputeHash($stream)
        return ([System.BitConverter]::ToString($hashBytes) -replace "-", "")
    }
    finally {
        $stream.Dispose()
        $algorithm.Dispose()
    }
}

function Save-FileSnapshot {
    param([System.IO.FileInfo]$File, [string]$RelativePath, [string]$Reason)
    $script:SnapshotSequence++
    $snapshotRelative = "{0:D6}__{1}" -f $script:SnapshotSequence, $RelativePath
    $snapshotPath = Join-Path $filesDirectory $snapshotRelative
    $snapshotParent = Split-Path -Parent $snapshotPath
    New-Item -ItemType Directory -Path $snapshotParent -Force | Out-Null

    $before = Get-Item -LiteralPath $File.FullName
    Copy-Item -LiteralPath $File.FullName -Destination $snapshotPath -Force
    $after = Get-Item -LiteralPath $File.FullName
    $saved = Get-Item -LiteralPath $snapshotPath
    $hash = Get-FileSha256 -Path $snapshotPath
    $stable = ($before.Length -eq $after.Length -and $before.LastWriteTimeUtc -eq $after.LastWriteTimeUtc -and $saved.Length -eq $after.Length)
    $record = [ordered]@{
        originalPath = $File.FullName
        relativePath = $RelativePath
        snapshotPath = $snapshotRelative
        size = $saved.Length
        sha256 = $hash
        lastWriteTimeUtc = $after.LastWriteTimeUtc.ToString("o")
        stableDuringCopy = $stable
        reason = $Reason
    }
    Add-Content -LiteralPath $manifestPath -Value ($record | ConvertTo-Json -Depth 5 -Compress) -Encoding UTF8
    Write-Timeline -Event "file-snapshot" -Data @{ path = $RelativePath; size = $saved.Length; sha256 = $hash; stable = $stable; reason = $Reason }
    return [pscustomobject]@{ Length = $after.Length; LastWriteTicks = $after.LastWriteTimeUtc.Ticks; Hash = $hash }
}

function Update-FileSnapshots {
    $seen = @{}
    foreach ($file in Get-CaptureFiles) {
        $relativePath = $file.FullName.Substring($BieCuiLeRoot.Length).TrimStart('\')
        $signature = "{0}:{1}" -f $file.Length, $file.LastWriteTimeUtc.Ticks
        $seen[$relativePath] = $true
        if (-not $script:FileState.ContainsKey($relativePath)) {
            try {
                $script:FileState[$relativePath] = Save-FileSnapshot -File $file -RelativePath $relativePath -Reason "initial"
            }
            catch {
                Write-Timeline -Event "file-snapshot-error" -Data @{ path = $relativePath; message = $_.Exception.Message }
            }
            continue
        }

        $known = $script:FileState[$relativePath]
        if ($signature -ne ("{0}:{1}" -f $known.Length, $known.LastWriteTicks)) {
            try {
                $script:FileState[$relativePath] = Save-FileSnapshot -File $file -RelativePath $relativePath -Reason "changed"
            }
            catch {
                Write-Timeline -Event "file-snapshot-error" -Data @{ path = $relativePath; message = $_.Exception.Message }
            }
        }
    }

    foreach ($knownPath in @($script:FileState.Keys)) {
        if (-not $seen.ContainsKey($knownPath)) {
            $script:FileState.Remove($knownPath)
            Write-Timeline -Event "file-removed" -Data @{ path = $knownPath }
        }
    }
}

function Save-ActivitySnapshot {
    $timestamp = Get-Date -Format "yyyyMMdd-HHmmss-fff"
    $activities = Invoke-AdbCapture -Arguments @("-s", $Device, "shell", "dumpsys", "activity", "activities")
    Set-Content -LiteralPath (Join-Path $screenDirectory "$timestamp-activities.txt") -Value $activities -Encoding UTF8
    Write-Timeline -Event "activity-snapshot" -Data @{ file = "$timestamp-activities.txt" }
}

function Save-NetworkSnapshot {
    $targetProcesses = @(Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Name -match "^(BieCuiLe|adb|emulator|tvbox_process)$" })
    $bieCuiLeWindow = $targetProcesses | Where-Object { $_.Name -eq "BieCuiLe" } | Select-Object -First 1
    $processIds = @($targetProcesses | ForEach-Object Id)
    $processById = @{}
    foreach ($process in $targetProcesses) {
        $processById[[int]$process.Id] = $process.Name
    }

    $connections = @(Get-NetTCPConnection -ErrorAction SilentlyContinue | Where-Object { $processIds -contains [int]$_.OwningProcess })
    foreach ($connection in $connections) {
        $name = $processById[[int]$connection.OwningProcess]
        $row = [pscustomobject]@{
            Timestamp = (Get-Date).ToString("o")
            Process = $name
            ProcessId = $connection.OwningProcess
            State = $connection.State
            LocalAddress = $connection.LocalAddress
            LocalPort = $connection.LocalPort
            RemoteAddress = $connection.RemoteAddress
            RemotePort = $connection.RemotePort
        }
        $row | Export-Csv -LiteralPath $networkPath -Append -NoTypeInformation -Encoding UTF8
    }
    $windowTitle = $null
    $windowHandle = $null
    if ($bieCuiLeWindow) {
        $windowTitle = $bieCuiLeWindow.MainWindowTitle
        $windowHandle = $bieCuiLeWindow.MainWindowHandle.ToInt64()
    }
    Write-Timeline -Event "network-snapshot" -Data @{
        processCount = $targetProcesses.Count
        connectionCount = $connections.Count
        windowTitle = $windowTitle
        windowHandle = $windowHandle
    }
}

function Write-Status {
    $state = [ordered]@{
        session = $sessionName
        state = "running"
        pid = $PID
        device = $Device
        startedAt = $startedAt.ToString("o")
        lastUpdatedAt = (Get-Date).ToString("o")
        snapshots = $script:SnapshotSequence
        watchedRoot = $BieCuiLeRoot
        adb = $adbPath
    }
    Set-Content -LiteralPath $statusPath -Value ($state | ConvertTo-Json -Depth 4) -Encoding UTF8
}

$startedAt = Get-Date
$manifestHeader = [ordered]@{
    session = $sessionName
    startedAt = $startedAt.ToString("o")
    device = $Device
    adb = $adbPath
    bieCuiLeRoot = $BieCuiLeRoot
    computer = $env:COMPUTERNAME
    user = $env:USERNAME
    powershell = $PSVersionTable.PSVersion.ToString()
    captureScope = @("adb-logcat", "activity-state", "window-state", "local-process-network", "json-caches", "settings", "ratings", "widgets", "spider-jars")
}
Set-Content -LiteralPath $metadataPath -Value ($manifestHeader | ConvertTo-Json -Depth 5) -Encoding UTF8
Set-Content -LiteralPath $networkPath -Value '"Timestamp","Process","ProcessId","State","LocalAddress","LocalPort","RemoteAddress","RemotePort"' -Encoding UTF8
Write-Timeline -Event "capture-start" -Data @{ device = $Device; adb = $adbPath }

try {
    $prelude = Invoke-AdbCapture -Arguments @("-s", $Device, "logcat", "-d", "-v", "threadtime")
    Set-Content -LiteralPath (Join-Path $sessionDirectory "logcat-before.txt") -Value $prelude -Encoding UTF8
    $script:LogcatProcess = Start-Process -FilePath $adbPath -ArgumentList @("-s", $Device, "logcat", "-v", "threadtime", "-T", "1") -WindowStyle Hidden -RedirectStandardOutput $logcatPath -RedirectStandardError $logcatErrorPath -PassThru
    Write-Timeline -Event "logcat-start" -Data @{ mode = "continuous"; history = "logcat-before.txt" }

    $deadline = $startedAt.AddMinutes($DurationMinutes)
    while ((Get-Date) -lt $deadline -and -not (Test-Path -LiteralPath (Join-Path $sessionDirectory "stop.request"))) {
        Update-FileSnapshots
        $now = Get-Date
        if (($now - $script:LastActivitySnapshot).TotalSeconds -ge $StatusIntervalSeconds) {
            try {
                Save-ActivitySnapshot
            }
            catch {
                Write-Timeline -Event "activity-snapshot-error" -Data @{ message = $_.Exception.Message }
            }
            $script:LastActivitySnapshot = $now
        }
        if (($now - $script:LastNetworkSnapshot).TotalSeconds -ge $StatusIntervalSeconds) {
            try {
                Save-NetworkSnapshot
            }
            catch {
                Write-Timeline -Event "network-snapshot-error" -Data @{ message = $_.Exception.Message }
            }
            $script:LastNetworkSnapshot = $now
        }
        if (($now - $script:LastStatus).TotalSeconds -ge $StatusIntervalSeconds) {
            Write-Status
            $script:LastStatus = $now
        }
        Start-Sleep -Seconds $SnapshotIntervalSeconds
    }

    Update-FileSnapshots
    Write-Timeline -Event "capture-stop-requested" -Data @{ reason = if (Test-Path -LiteralPath (Join-Path $sessionDirectory "stop.request")) { "user" } else { "duration" } }
}
catch {
    Write-Timeline -Event "capture-error" -Data @{ message = $_.Exception.Message }
    throw
}
finally {
    if ($script:LogcatProcess -and -not $script:LogcatProcess.HasExited) {
        Stop-Process -Id $script:LogcatProcess.Id -Force -ErrorAction SilentlyContinue
    }
    $finalStatus = [ordered]@{
        session = $sessionName
        state = "stopped"
        pid = $PID
        device = $Device
        startedAt = $startedAt.ToString("o")
        stoppedAt = (Get-Date).ToString("o")
        snapshots = $script:SnapshotSequence
    }
    Set-Content -LiteralPath $statusPath -Value ($finalStatus | ConvertTo-Json -Depth 4) -Encoding UTF8
    if ((Test-Path -LiteralPath $activeSessionFile) -and (Get-Content -Raw -LiteralPath $activeSessionFile).Trim() -eq $sessionDirectory) {
        Set-Content -LiteralPath $activeSessionFile -Value "" -Encoding UTF8
    }
    Write-Output $sessionDirectory
}
