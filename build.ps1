<#
.SYNOPSIS
    Builds KAAPlay (Windows). Actions run in order; with none, it builds.

        .\build.ps1 [clean] [build] [test] [run] [-Debug] [-- <arguments for KAAPlay>]

    clean   deletes this build's folder
    build   configures (first time: downloads FFmpeg, uniapi, nlohmann/json, the WebView2 SDK) and
            builds
    test    builds, then runs the self-test (kaaplay --selftest, silent) into build\debug\selftest
            and prints its summary; fails if a step did. Debug build only.
    run     builds, then starts KAAPlay with the arguments after --

    Without -Debug: the release, in build\release. No self-test in it: none of its code, nor its
            switches (--selftest, --remote-debugging-port), and web\ embedded without its
            "// #if TESTS" regions.
    -Debug  the debug build, in build\debug: compiled without optimisation, with the self-test.
#>
# (A plain script, not [CmdletBinding()]: there -Debug is PowerShell's own common parameter.)
param([switch]$Debug)
$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$Config = if ($Debug) { 'Debug' } else { 'Release' }
$BuildDir = Join-Path $Root "build\$($Config.ToLower())"

# The actions first; whatever follows (after --, which PowerShell itself takes away) is KAAPlay's.
$Actions = @()
$runArgs = @()
foreach ($arg in $args) {
    if ($runArgs.Count -eq 0 -and $arg -in 'clean', 'build', 'test', 'run') { $Actions += $arg }
    elseif ($arg -ne '--') { $runArgs += $arg }
}
if ($runArgs.Count -and $Actions -notcontains 'run') { throw "unknown action: $($runArgs[0]) (clean, build, test, run)" }
if (-not $Actions) { $Actions = @('build') }
if (-not $Debug -and $Actions -contains 'test') { throw 'The release has no self-test: .\build.ps1 -Debug test' }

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
        $tests = if ($Debug) { 'ON' } else { 'OFF' }
        Step "Configure ($Config$(if ($Debug) { ', with the self-test' } else { ', no self-test' })) in $BuildDir"
        Run cmake -S $Root -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DKAAPLAY_TESTS=$tests"
    }
    Step "Build ($Config)"
    Run cmake --build $BuildDir
}

function Invoke-Test {
    Invoke-Build
    $folder = Join-Path $BuildDir 'selftest'
    if (Test-Path $folder) { Remove-Item -Recurse -Force $folder }
    Step "Self-test (silent) into $folder"
    $exe = Join-Path $BuildDir 'kaaplay.exe'
    $process = Start-Process -FilePath $exe -ArgumentList "--selftest=`"$folder`"" -PassThru -Wait
    $summary = Join-Path $folder 'summary.txt'
    if (Test-Path $summary) { Get-Content $summary | Write-Host } else { Write-Host 'No summary written.' -ForegroundColor Red }
    if ($process.ExitCode -ne 0) { throw "self-test failed (exit code $($process.ExitCode)); see $folder\report.json" }
}

foreach ($action in $Actions) {
    switch ($action) {
        'clean' { Step "Clean $BuildDir"; if (Test-Path $BuildDir) { Remove-Item -Recurse -Force $BuildDir } }
        'build' { Invoke-Build }
        'test' { Invoke-Test }
        'run' {
            Invoke-Build
            Step "Run KAAPlay $runArgs"
            & (Join-Path $BuildDir 'kaaplay.exe') @runArgs
        }
        default { throw "unknown action: $action (clean, build, test, run)" }
    }
}
