param(
    [Parameter(Mandatory)] [string] $Build,
    [Parameter(Mandatory)] [string] $Zig
)

$ErrorActionPreference = 'Stop'
$Build = (Resolve-Path -LiteralPath $Build).Path
$Zig = (Resolve-Path -LiteralPath $Zig).Path
$runtime = (Resolve-Path "$PSScriptRoot/../../runtime").Path
$fixture = Join-Path $PSScriptRoot 'windows_library_fixture.c'
$exe = Join-Path $Build 'engage-recomp.exe'
$imports = Join-Path $Build 'engage-recomp.dll.a'
$sandbox = Join-Path $Build ('Prueba ' + [char]0x00f1 + ' ' + [guid]::NewGuid())
New-Item -ItemType Directory -Path $sandbox | Out-Null
$sourceId = Get-Content (Join-Path $runtime 'gamelib.h') |
    Select-String '^#define GAMELIB_ID "(engage-[^"]+)"$'
$game = Join-Path $sandbox 'engagegame.dll'
$mods = Join-Path $sandbox 'engagemods.dll'
[IO.File]::WriteAllText("$game.id", $sourceId.Matches[0].Groups[1].Value)

function Build-Fixture([string] $Output, [string] $Define) {
    & $Zig cc -target x86_64-windows-gnu -O1 -shared "-I$runtime" $Define $fixture $imports -o $Output
    if ($LASTEXITCODE -ne 0) { throw "Fixture compilation failed for $Output" }
}

Build-Fixture $game '-DFIXTURE_ABI=GAMELIB_ABI'
Build-Fixture $mods '-DMOD_FIXTURE'
function Test-Fixture([int] $ExpectedExit) {
    $log = Join-Path $sandbox 'check.log'
    $launch = @{
        FilePath = $exe
        ArgumentList = @('--check-libraries', ('"' + $sandbox + '"'))
        WindowStyle = 'Hidden'
        Wait = $true
        PassThru = $true
        RedirectStandardError = $log
    }
    $process = Start-Process @launch
    Get-Content -LiteralPath $log
    if ($process.ExitCode -ne $ExpectedExit) {
        $hex = ('0x{0:X8}' -f ($process.ExitCode -band 0xFFFFFFFFL))
        throw "Expected runtime exit $ExpectedExit, got $($process.ExitCode) ($hex)"
    }
}

Test-Fixture 0
Build-Fixture $game '-DFIXTURE_ABI=999'
Test-Fixture 1
Write-Output 'Windows DLL fixtures passed'
exit 0
