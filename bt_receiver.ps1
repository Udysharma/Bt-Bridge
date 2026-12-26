param(
    [Parameter(Mandatory = $true)]
    [ValidateSet("list", "connect")]
    [string]$Mode,
    [string]$DeviceId = ""
)

$ErrorActionPreference = "Stop"
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8

Add-Type -AssemblyName System.Runtime.WindowsRuntime
$null = [Windows.Devices.Enumeration.DeviceInformation, Windows.Devices.Enumeration, ContentType = WindowsRuntime]
$null = [Windows.Media.Audio.AudioPlaybackConnection, Windows.Media.Audio, ContentType = WindowsRuntime]
$null = [Windows.Media.Audio.AudioPlaybackConnectionOpenResult, Windows.Media.Audio, ContentType = WindowsRuntime]
$null = [Windows.Media.Audio.AudioPlaybackConnectionOpenResultStatus, Windows.Media.Audio, ContentType = WindowsRuntime]
$null = [Windows.Media.Audio.AudioPlaybackConnectionState, Windows.Media.Audio, ContentType = WindowsRuntime]

$asTaskGeneric = ([System.WindowsRuntimeSystemExtensions].GetMethods() | Where-Object {
    $_.Name -eq 'AsTask' -and
    $_.GetParameters().Count -eq 1 -and
    $_.GetParameters()[0].ParameterType.Name -eq 'IAsyncOperation`1'
})[0]

function Await-WinRt($WinRtTask, $ResultType) {
    $asTask = $asTaskGeneric.MakeGenericMethod($ResultType)
    $netTask = $asTask.Invoke($null, @($WinRtTask))
    $netTask.Wait(-1) | Out-Null
    return $netTask.Result
}

function Emit-Json($obj) {
    Write-Output ($obj | ConvertTo-Json -Compress -Depth 4)
    [Console]::Out.Flush()
}

try {
    $selector = [Windows.Media.Audio.AudioPlaybackConnection]::GetDeviceSelector()
    $devices = Await-WinRt ([Windows.Devices.Enumeration.DeviceInformation]::FindAllAsync($selector)) ([Windows.Devices.Enumeration.DeviceInformationCollection])

    if ($Mode -eq "list") {
        $items = @()
        foreach ($d in $devices) {
            $items += [ordered]@{
                id   = $d.Id
                name = $d.Name
            }
        }
        Emit-Json @{ ok = $true; devices = $items }
        exit 0
    }

    if ($Mode -eq "connect") {
        if (-not $DeviceId) {
            Emit-Json @{ ok = $false; state = "error"; message = "No DeviceId provided." }
            exit 1
        }
        $target = $devices | Where-Object { $_.Id -eq $DeviceId } | Select-Object -First 1
        $targetName = if ($target) { $target.Name } else { "Selected device" }

        $conn = [Windows.Media.Audio.AudioPlaybackConnection]::TryCreateFromId($DeviceId)
        if ($null -eq $conn) {
            Emit-Json @{ ok = $false; state = "error"; message = "Windows could not create an audio connection for $targetName. Make sure it is paired and Bluetooth is ON." }
            exit 1
        }

        Emit-Json @{ ok = $true; state = "connecting"; name = $targetName; message = "Connecting to $targetName..." }
        $conn.Start()
        $openResult = Await-WinRt ($conn.OpenAsync()) ([Windows.Media.Audio.AudioPlaybackConnectionOpenResult])

        if ($openResult.Status -ne [Windows.Media.Audio.AudioPlaybackConnectionOpenResultStatus]::Success) {
            $errMsg = "Failed to open audio connection ($($openResult.Status))."
            if ($openResult.ExtendedError) {
                $errMsg += " " + $openResult.ExtendedError.Message
            }
            $conn.Dispose()
            Emit-Json @{ ok = $false; state = "error"; name = $targetName; message = $errMsg }
            exit 1
        }

        Emit-Json @{ ok = $true; state = "connected"; name = $targetName; message = "Receiving Bluetooth audio from $targetName." }

        # WinRT reports State=Closed briefly right after OpenAsync succeeds before transitioning to Opened.
        $seenOpened = $false
        $openedAt = [DateTime]::UtcNow

        # Keep alive until stdin sends STOP or closes, or connection drops after opening.
        while ($true) {
            $st = $conn.State
            if ($st -eq [Windows.Media.Audio.AudioPlaybackConnectionState]::Opened) {
                $seenOpened = $true
            }
            elseif ($st -eq [Windows.Media.Audio.AudioPlaybackConnectionState]::Closed) {
                $elapsed = ([DateTime]::UtcNow - $openedAt).TotalSeconds
                if ($seenOpened -or $elapsed -gt 5.0) {
                    Emit-Json @{ ok = $true; state = "disconnected"; name = $targetName; message = "$targetName disconnected." }
                    break
                }
            }
            if ([Console]::In.Peek() -ne -1) {
                $line = [Console]::In.ReadLine()
                if ($null -eq $line -or $line.Trim() -eq "STOP") {
                    break
                }
            }
            Start-Sleep -Milliseconds 350
        }

        $conn.Dispose()
        Emit-Json @{ ok = $true; state = "idle"; name = ""; message = "Bluetooth receiver stopped." }
        exit 0
    }
}
catch {
    Emit-Json @{ ok = $false; state = "error"; message = $_.Exception.Message }
    exit 1
}
