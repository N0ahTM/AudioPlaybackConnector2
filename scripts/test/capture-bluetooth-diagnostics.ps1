param(
    [Parameter(Mandatory)]
    [ValidatePattern('^[a-zA-Z0-9_-]{1,60}$')]
    [string]$Phase,
    [string]$OutputDirectory = '',
    [string]$Observation = '',
    [string]$SourceModel = '',
    [string]$SourceOS = ''
)

# Read-only snapshot: never connects, starts/stops the app, changes power policy,
# records audio or uploads data. Run elevated as the same user for powercfg /requests.
$ErrorActionPreference = 'Stop'
if (-not $IsWindows -or [IntPtr]::Size -ne 8) { throw 'Use 64-bit PowerShell 7 on Windows.' }
if (-not $OutputDirectory) {
    $OutputDirectory = Join-Path $env:LOCALAPPDATA 'AudioPlaybackConnector2-Diagnostics'
}
$started = [DateTimeOffset]::Now
$snapshot = Join-Path $OutputDirectory ($started.ToString('yyyyMMdd-HHmmss-fff') + '-' + $Phase)
if (Test-Path -LiteralPath $snapshot) { throw 'Snapshot already exists.' }
New-Item -ItemType Directory -Path $snapshot -Force | Out-Null
$results = [ordered]@{}
function Save-Data([string]$Name, [scriptblock]$Read) {
    try {
        $data = & $Read
        ConvertTo-Json -InputObject @($data) -Depth 8 | Set-Content -LiteralPath (Join-Path $snapshot "$Name.json") -Encoding utf8
        $results[$Name] = 'captured'
    } catch {
        $_.Exception.Message | Set-Content -LiteralPath (Join-Path $snapshot "$Name.error.txt") -Encoding utf8
        $results[$Name] = 'unavailable'
    }
}

if (-not ('ApcDiagnostics.AudioEndpoints' -as [type])) {
    Add-Type -Path (Join-Path $PSScriptRoot 'AudioEndpoints.cs')
}
Save-Data 'audio-endpoints' { [ApcDiagnostics.AudioEndpoints]::Read() }
Save-Data 'windows' {
    Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion' |
        Select-Object ProductName,DisplayVersion,CurrentBuild,UBR
}
Save-Data 'bluetooth-drivers' {
    Get-CimInstance Win32_PnPSignedDriver | Where-Object DeviceClass -EQ 'BLUETOOTH' |
        Select-Object DeviceName,DeviceID,DriverVersion,DriverDate,Manufacturer
}
Save-Data 'battery' { Get-CimInstance Win32_Battery | Select-Object BatteryStatus,EstimatedChargeRemaining }
# Every present capture endpoint from the PnP view. It includes the "<source> A2DP SNK" endpoint of a
# connected source, which IMMDeviceEnumerator does not list, next to ordinary microphones.
Save-Data 'present-capture-endpoints' {
    Get-PnpDevice -Class AudioEndpoint -PresentOnly | Where-Object InstanceId -Like 'SWD\MMDEVAPI\{0.0.1.*' |
        Select-Object FriendlyName,InstanceId,Status
}
$packages = @()
try {
    $packages = @(Get-AppxPackage '*AudioPlaybackConnector*')
} catch {
    # Keep collecting: without the package list only the CLI status and device list are skipped.
    $results['packages-query'] = $_.Exception.Message
}
Save-Data 'packages' { $packages | Select-Object Name,Version,Architecture,PackageFamilyName,InstallLocation }
$processes = @(Get-Process AudioPlaybackConnector2 -ErrorAction SilentlyContinue)
Save-Data 'processes' { $processes | Select-Object Id,StartTime,Path }

# Only query an already running app with its matching installed CLI. Avoid alias
# ambiguity if Store and GitHub channels are installed together.
foreach ($process in $processes) {
    $package = $packages | Where-Object {
        $process.Path -and $process.Path.StartsWith($_.InstallLocation + '\', [StringComparison]::OrdinalIgnoreCase)
    } | Select-Object -First 1
    if (-not $package) { $results["cli-$($process.Id)"] = 'unavailable: no matching installed package'; continue }
    $cli = Join-Path $package.InstallLocation 'AudioPlaybackConnector2.Control\AudioPlaybackConnector2.Control.exe'
    foreach ($command in @('status','list')) {
        try {
            & $cli $command --json *> (Join-Path $snapshot "app-$($process.Id)-$command.json")
            $results["cli-$($process.Id)-$command"] = "exit=$LASTEXITCODE"
        } catch { $results["cli-$($process.Id)-$command"] = $_.Exception.Message }
    }
}
foreach ($query in @(
    @{Name='power-requests'; Arguments=@('/requests')},
    @{Name='power-overrides'; Arguments=@('/requestsoverride')},
    @{Name='power-states'; Arguments=@('/a')},
    @{Name='power-scheme'; Arguments=@('/getactivescheme')},
    @{Name='power-sleep-settings'; Arguments=@('/query','SCHEME_CURRENT','SUB_SLEEP')}
)) {
    & powercfg @($query.Arguments) *> (Join-Path $snapshot ($query.Name + '.txt'))
    $results[$query.Name] = "exit=$LASTEXITCODE"
}

$logCandidates = @(
    (Join-Path $env:LOCALAPPDATA 'AudioPlaybackConnector2\AudioPlaybackConnector2.log'),
    (Join-Path $env:TEMP 'AudioPlaybackConnector2\AudioPlaybackConnector2.log')
)
foreach ($package in $packages) {
    $logCandidates += Join-Path $env:LOCALAPPDATA ('Packages\' + $package.PackageFamilyName + '\LocalCache\Local\AudioPlaybackConnector2\AudioPlaybackConnector2.log')
}
$index = 0
Save-Data 'log-files' {
    foreach ($path in ($logCandidates | Select-Object -Unique)) {
        if (Test-Path -LiteralPath $path) {
            $file = Get-Item -LiteralPath $path
            Get-Content -LiteralPath $path -Tail 300 | Set-Content -LiteralPath (Join-Path $snapshot "app-log-$index.txt") -Encoding utf8
            [pscustomobject]@{source=$path;length=$file.Length;lastWriteUtc=$file.LastWriteTimeUtc;copy="app-log-$index.txt"}
            $index++
        }
    }
}
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
[ordered]@{
    phase=$Phase; started=$started.ToString('o'); completed=[DateTimeOffset]::Now.ToString('o')
    elevated=$admin; sourceModel=$SourceModel; sourceOS=$SourceOS; observation=$Observation
    results=$results
    interpretation='Sequential observations, not an atomic snapshot. Endpoint present/active does not prove audible playback. Missing or failed power data is not an empty request list.'
} | ConvertTo-Json -Depth 6 | Set-Content -LiteralPath (Join-Path $snapshot 'snapshot.json') -Encoding utf8
Write-Output "Snapshot: $snapshot"
if (-not $admin) { Write-Warning 'Power requests require elevation; check exit codes in snapshot.json.' }
Write-Output 'Contains device identifiers and log excerpts. Review before sharing.'
