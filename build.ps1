<#
.SYNOPSIS
    Builds KAAPlay (Windows). Actions run in order; with none, it builds.

        .\build.ps1 [clean] [build] [run] [-Config Release|Debug] [-- <arguments for KAAPlay>]

    clean   deletes the build folder
    build   configures (first time: downloads FFmpeg, nlohmann/json, the WebView2 SDK) and builds
    run     builds, then starts build\KAAPlay.exe with the arguments after --
#>
[CmdletBinding(PositionalBinding = $false)]
param(
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo')][string]$Config = 'Release',
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Actions
)
$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$BuildDir = Join-Path $Root 'build'

$runArgs = @()
$split = [array]::IndexOf($Actions, '--')
if ($split -ge 0) {
    $runArgs = $Actions[($split + 1)..($Actions.Count - 1)]
    $Actions = if ($split -gt 0) { $Actions[0..($split - 1)] } else { @() }
}
if (-not $Actions) { $Actions = @('build') }

function Step($text) { Write-Host "==> $text" -ForegroundColor Cyan }

function Run {
    & $args[0] @($args | Select-Object -Skip 1)
    if ($LASTEXITCODE -ne 0) { throw "failed (exit code $LASTEXITCODE): $($args -join ' ')" }
}

# Brings the Visual Studio C++ build environment (compiler, Windows SDK, CMake, Ninja) into this
# session, unless it is already there.
function Use-VisualStudio {
    if ((Get-Command cl.exe -ErrorAction SilentlyContinue) -and (Get-Command cmake -ErrorAction SilentlyContinue) -and
        (Get-Command ninja -ErrorAction SilentlyContinue)) { return }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path $vswhere)) { throw 'Visual Studio 2022 (or Build Tools) not found: vswhere.exe is missing.' }
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'No Visual Studio with the C++ tools found ("Desktop development with C++").' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    Step "Visual Studio environment ($vs)"
    $lines = cmd /c "`"$vcvars`" >nul 2>&1 && set"
    if ($LASTEXITCODE -ne 0) { throw "vcvars failed: $vcvars" }
    foreach ($line in $lines) {
        $eq = $line.IndexOf('=')
        if ($eq -gt 0) { Set-Item -Path "env:$($line.Substring(0, $eq))" -Value $line.Substring($eq + 1) }
    }
}

function Invoke-Build {
    Use-VisualStudio
    if (-not (Test-Path (Join-Path $BuildDir 'CMakeCache.txt'))) {
        Step "Configure ($Config)"
        Run cmake -S $Root -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config"
    }
    Step 'Build'
    Run cmake --build $BuildDir
}

foreach ($action in $Actions) {
    switch ($action) {
        'clean' { Step 'Clean'; if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir } }
        'build' { Invoke-Build }
        'run' {
            Invoke-Build
            Step "Run KAAPlay $runArgs"
            & (Join-Path $BuildDir 'KAAPlay.exe') @runArgs
        }
        default { throw "unknown action: $action (clean, build, run)" }
    }
}
