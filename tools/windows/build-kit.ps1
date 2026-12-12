param(
    [Parameter(Mandatory)] [string] $Ucrt,
    [Parameter(Mandatory)] [string] $Python,
    [string] $Output = 'build/dist/Engage-Recomp-0.3.11-windows-x64.zip'
)

$ErrorActionPreference = 'Stop'
$Ucrt = (Resolve-Path -LiteralPath $Ucrt).Path
$Python = (Resolve-Path -LiteralPath $Python).Path
$project = (Resolve-Path "$PSScriptRoot/../..").Path
$env:Path = (Join-Path $Ucrt 'bin') + ';' + $env:Path

function Run([string] $Program, [string[]] $Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Program exited with code $LASTEXITCODE" }
}

Push-Location $project
try {
    Run $Python @('-m', 'PyInstaller', '--noconfirm', '--distpath', 'build/windows-helper',
                  '--workpath', 'build/pyinstaller-generator', 'tools/engagegen.spec')
    Run $Python @('tools/pe_no_cfg.py', 'build/windows-helper/engagegen/engagegen.exe')

    $header = (Resolve-Path 'runtime/gamelib.h').Path
    $icon = Join-Path $project 'build/windows-installer/engage.ico'
    & "$PSScriptRoot/make-icon.ps1" 'docs/icon/engage.png' $icon
    Run $Python @('-m', 'PyInstaller', '--noconfirm', '--onefile', '--console',
                  '--name', 'Install Engage', '--icon', $icon, '--paths', 'tools/linux', '--paths', 'tools',
                  '--paths', 'tools/shader_prep', '--add-data', "$header;.",
                  '--distpath', 'build/windows-installer', '--workpath', 'build/pyinstaller-installer',
                  '--specpath', 'build/pyinstaller-installer', 'tools/windows/install.py')
    Run $Python @('-m', 'PyInstaller', '--noconfirm', '--onefile', '--windowed',
                  '--name', 'Play Engage', '--icon', $icon, '--paths', 'tools/linux', '--paths', 'tools',
                  '--paths', 'tools/shader_prep', '--add-data', "$header;.",
                  '--distpath', 'build/windows-installer', '--workpath', 'build/pyinstaller-installer',
                  '--specpath', 'build/pyinstaller-installer', 'tools/windows/install.py')

    Run $Python @('tools/windows/notices.py', '--ucrt', $Ucrt, '--ffmpeg', 'build/deps-win',
                  '--notices', 'build/windows-notices', '--output', 'build/dist/corresponding-sources')
    Run $Python @('tools/windows/package.py', '--build', 'build/windows-lgpl',
                  '--generator', 'build/windows-helper/engagegen', '--zig', 'build/zig',
                  '--installer', 'build/windows-installer/Install Engage.exe',
                  '--launcher', 'build/windows-installer/Play Engage.exe',
                  '--ucrt', $Ucrt, '--ffmpeg', 'build/deps-win',
                  '--notices', 'build/windows-notices', '--output', $Output)
}
finally {
    Pop-Location
}
