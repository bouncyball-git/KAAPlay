<#
.SYNOPSIS
    Builds KAAPlay (Windows). Actions run in order; with none, it builds.

        .\build.ps1 [clean] [build] [test] [run] [-Config Release|Debug] [-Final] [-- <arguments for KAAPlay>]

    clean   deletes the build folder
    build   configures (first time: downloads FFmpeg, nlohmann/json, the WebView2 SDK) and builds
    test    builds, then runs the self-test (KAAPlay --selftest, silent) into <build>\selftest and
            prints its summary; fails if a step did
    run     builds, then starts KAAPlay with the arguments after --

    -Final  a release without the self-test (KAAPLAY_TESTS=OFF: web/ embedded without its
            "// #if TESTS" regions), in build-final. No test action.
#>
[CmdletBinding(PositionalBinding = $false)]
param(
    [ValidateSet('Release', 'Debug', 'RelWithDebInfo')][string]$Config = 'Release',
    [switch]$Final,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Actions
)
$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$BuildDir = Join-Path $Root $(if ($Final) { 'build-final' } else { 'build' })

$runArgs = @()
$split = [array]::IndexOf($Actions, '--')
if ($split -ge 0) {
    $runArgs = $Actions[($split + 1)..($Actions.Count - 1)]
    $Actions = if ($split -gt 0) { $Actions[0..($split - 1)] } else { @() }
}
if (-not $Actions) { $Actions = @('build') }
if ($Final -and $Actions -contains 'test') { throw 'A final build has no self-test: run test without -Final' }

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
        $tests = if ($Final) { 'OFF' } else { 'ON' }
        Step "Configure ($Config$(if ($Final) { ', final: no self-test' })) in $BuildDir"
        Run cmake -S $Root -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DKAAPLAY_TESTS=$tests"
    }
    Step 'Build'
    Run cmake --build $BuildDir
}

function Invoke-Test {
    Invoke-Build
    $folder = Join-Path $BuildDir 'selftest'
    if (Test-Path $folder) { Remove-Item -Recurse -Force $folder }
    Step "Self-test (silent) into $folder"
    $exe = Join-Path $BuildDir 'KAAPlay.exe'
    $process = Start-Process -FilePath $exe -ArgumentList "--selftest=`"$folder`"" -PassThru -Wait
    $summary = Join-Path $folder 'summary.txt'
    if (Test-Path $summary) { Get-Content $summary | Write-Host } else { Write-Host 'No summary written.' -ForegroundColor Red }
    if ($process.ExitCode -ne 0) { throw "self-test failed (exit code $($process.ExitCode)); see $folder\report.json" }
}

foreach ($action in $Actions) {
    switch ($action) {
        'clean' { Step 'Clean'; if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir } }
        'build' { Invoke-Build }
        'test' { Invoke-Test }
        'run' {
            Invoke-Build
            Step "Run KAAPlay $runArgs"
            & (Join-Path $BuildDir 'KAAPlay.exe') @runArgs
        }
        default { throw "unknown action: $action (clean, build, test, run)" }
    }
}
