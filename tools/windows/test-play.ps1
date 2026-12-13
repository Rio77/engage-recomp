param(
    [Parameter(Mandatory)] [string] $Exe,
    [Parameter(Mandatory)] [string] $Library,
    [Parameter(Mandatory)] [string] $GameFiles,
    [Parameter(Mandatory)] [string] $Results,
    [string] $Save,
    [string] $Replay,
    [string] $Cache,
    [string] $Mods,
    [string] $ModsLibrary,
    [string] $Amiibo,
    [string] $Cheats,
    [string] $Settings,
    [ValidateSet(30, 60, 75, 120)] [int] $Fps = 60,
    [int] $MeasureFromFrame = 0,
    [int] $EndFrame = 1500,
    [int] $TimeoutSeconds = 300
)

$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path -LiteralPath $Exe).Path
$Library = (Resolve-Path -LiteralPath $Library).Path
$GameFiles = (Resolve-Path -LiteralPath $GameFiles).Path
$root = (New-Item -ItemType Directory -Path $Results).FullName
New-Item -ItemType Directory -Path (Join-Path $root 'build') | Out-Null
if ($Save) { Copy-Item -LiteralPath $Save -Destination (Join-Path $root 'save') -Recurse }
if ($Cache) { Copy-Item -LiteralPath $Cache -Destination (Join-Path $root 'cache') -Recurse }
if ($Mods) { Copy-Item -LiteralPath $Mods -Destination (Join-Path $root 'mods') -Recurse }
if ($Amiibo) { Copy-Item -LiteralPath $Amiibo -Destination (Join-Path $root 'Amiibo') -Recurse }
if ($Cheats) { Copy-Item -LiteralPath $Cheats -Destination (Join-Path $root 'cheats.txt') }
Set-Content -LiteralPath (Join-Path $root 'engage-fps') -Value $Fps -Encoding ascii
if ($Settings) {
    $ini = Get-Content -LiteralPath $Settings -Raw
    $ini -replace '(?m)^engage_fps\s*=\s*\d+', "engage_fps = $Fps" |
        Set-Content -LiteralPath (Join-Path $root 'fe3hrecomp.ini') -Encoding ascii
}

$csv = Join-Path $root 'frames.csv'
$log = Join-Path $root 'runtime.log'
$variables = @{
    LARECOMP_GAME_LIB = $Library
    LARECOMP_MODS_LIB = $(if ($ModsLibrary) { (Resolve-Path -LiteralPath $ModsLibrary).Path })
    LARECOMP_DATA_ROOT = $root
    LARECOMP_SAVE_DIR = (Join-Path $root 'save')
    LARECOMP_WINDOW = '1280x720'
    LARECOMP_WINDOW_SHOT = [string]$EndFrame
    LARECOMP_EXIT_AFTER_SHOT = '1'
    LARECOMP_STDIO = '1'
    LARECOMP_FPS_INTERVAL = '1'
    LARECOMP_FRAMETIME_LOG = $csv
    ENGAGE_TEST_INPUT_FILE = $(if ($Replay) { (Resolve-Path -LiteralPath $Replay).Path })
}
$prior = @{}
foreach ($key in $variables.Keys) {
    $prior[$key] = [Environment]::GetEnvironmentVariable($key)
    [Environment]::SetEnvironmentVariable($key, $variables[$key])
}
try {
    $launch = @{
        FilePath = $Exe
        ArgumentList = @('--play', ('"' + $GameFiles + '"'))
        WorkingDirectory = $root
        WindowStyle = 'Normal'
        PassThru = $true
        RedirectStandardError = $log
        RedirectStandardOutput = (Join-Path $root 'stdout.log')
    }
    $process = Start-Process @launch
}
finally {
    foreach ($key in $prior.Keys) { [Environment]::SetEnvironmentVariable($key, $prior[$key]) }
}
if (!$process.WaitForExit($TimeoutSeconds * 1000)) {
    Stop-Process -Id $process.Id -ErrorAction SilentlyContinue
    throw "Timed out waiting for frame $EndFrame. See $log"
}
$process.Refresh()
if ($process.ExitCode -ne 0 -or !(Test-Path -LiteralPath (Join-Path $root 'build/window.png'))) {
    throw "The runtime did not capture frame $EndFrame. Exit code $($process.ExitCode). See $log"
}
# The last frame includes a synchronous GPU readback for the screenshot.
$rows = @(Import-Csv -LiteralPath $csv | Where-Object {
    [long]$_.frame -ge $MeasureFromFrame -and [long]$_.frame -lt $EndFrame
})
if ($rows.Count -eq 0) { throw 'No timings were collected for the requested measurement range' }
$culture = [System.Globalization.CultureInfo]::InvariantCulture
$first = [double]::Parse($rows[0].t_mono_ms, $culture)
$times = @($rows | Where-Object { [double]::Parse($_.t_mono_ms, $culture) -ge $first + 10000 } |
    ForEach-Object { [double]::Parse($_.dt_ms, $culture) } | Sort-Object)
if ($times.Count -gt 0) {
    $duration = ($times | Measure-Object -Sum).Sum
    [pscustomobject]@{
        Frames = $times.Count
        Seconds = [math]::Round(($duration / 1000), 2)
        FPS = [math]::Round(($times.Count * 1000 / $duration), 2)
        P99Ms = $times[[math]::Ceiling($times.Count * 0.99) - 1]
        WorstFrameMs = $times[-1]
        FramesOver18MsPct = [math]::Round((@($times | Where-Object { $_ -gt 18.2 }).Count * 100 / $times.Count), 2)
        FramesOver25MsPerMinute = [math]::Round((@($times | Where-Object { $_ -gt 25 }).Count * 60000 / $duration), 2)
    }
} else {
    throw 'The measurement range ended during the 10-second warmup'
}
