<#
.SYNOPSIS
    Builds KAAPlay (Windows). Actions run in order; with none, it builds.

        .\build.ps1 [clean] [build] [test] [run] [package] [-Debug] [-Uniapi <which>] [-- <arguments for KAAPlay>]

    clean   deletes this build's folder
    build   configures (first time: downloads FFmpeg, uniapi, nlohmann/json, the WebView2 SDK) and
            builds
    test    builds, then runs the self-test (kaaplay --selftest, silent) into build\debug\selftest
            and prints its summary; fails if a step did. Debug build only.
    run     builds, then starts KAAPlay with the arguments after --
    package builds the release, then makes build\KAAPlay-<version>-windows-x64.zip: kaaplay.exe,
            the FFmpeg DLLs it uses, the Visual C++ runtime, LICENSE.txt (GPL-3.0) and
            LICENSE-FFmpeg.txt (LGPL-3.0), in one folder: unzipped anywhere, it runs. kaaplay.exe
            and the FFmpeg DLLs are packed with UPX (its latest release, downloaded once into
            build\tools; the runtime's Microsoft-signed DLLs are left as they are). Release only.

    Without -Debug: the release, in build\release. No self-test in it: none of its code, nor its
            switches (--selftest, --remote-debugging-port), and web\ embedded without its
            "// #if TESTS" regions.
    -Debug  the debug build, in build\debug: compiled without optimisation, with the self-test.
    -Uniapi which uniapi to build with: a commit, tag or branch of its GitHub repository (main: the
            newest, fetched again at each build), or a local checkout's folder (D:\devel\uniapi:
            its changes show at once). Without it: the commit CMakeLists.txt pins
            (KAAPLAY_UNIAPI_PIN), also after a build that had it.
#>
# (A plain script, not [CmdletBinding()]: there -Debug is PowerShell's own common parameter.)
param([switch]$Debug)
$ErrorActionPreference = 'Stop'
$Root = $PSScriptRoot
$Config = if ($Debug) { 'Debug' } else { 'Release' }
$BuildDir = Join-Path $Root "build\$($Config.ToLower())"

# -Uniapi <which> is read here, not declared in param(): a plain script binds its parameters by
# position too, and "test" would become the uniapi. The actions first; whatever follows (after --,
# which PowerShell itself takes away) is KAAPlay's.
$Uniapi = ''
$Actions = @()
$runArgs = @()
for ($i = 0; $i -lt $args.Count; $i++) {
    $arg = [string]$args[$i]
    if ($runArgs.Count -eq 0 -and ($arg -ieq '-Uniapi' -or $arg -ieq '-Uniapi:')) {  # (-Uniapi:main comes as two)
        if ($i + 1 -ge $args.Count) { throw '-Uniapi needs a value: a commit, tag or branch (main), or a folder' }
        $Uniapi = [string]$args[++$i]
    } elseif ($runArgs.Count -eq 0 -and $arg -like '-Uniapi:*') { $Uniapi = $arg.Substring(8) }
    elseif ($runArgs.Count -eq 0 -and $arg -in 'clean', 'build', 'test', 'run', 'package') { $Actions += $arg }
    elseif ($arg -ne '--') { $runArgs += $arg }
}
if ($runArgs.Count -and $Actions -notcontains 'run') { throw "unknown action: $($runArgs[0]) (clean, build, test, run, package)" }
if (-not $Actions) { $Actions = @('build') }
# A folder as its full path (CMake resolves a relative one from the build folder).
if ($Uniapi -and (Test-Path -LiteralPath $Uniapi -PathType Container)) { $Uniapi = (Resolve-Path -LiteralPath $Uniapi).Path }
if (-not $Debug -and $Actions -contains 'test') { throw 'The release has no self-test: .\build.ps1 -Debug test' }
if ($Debug -and $Actions -contains 'package') { throw 'A package is of the release: .\build.ps1 package' }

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

# The uniapi the build folder was configured with (KAAPLAY_UNIAPI; $null: none yet).
function Get-ConfiguredUniapi {
    $cache = Join-Path $BuildDir 'CMakeCache.txt'
    if (-not (Test-Path $cache)) { return $null }
    $line = Select-String -Path $cache -Pattern '^KAAPLAY_UNIAPI:[A-Z]+=(.*)$' | Select-Object -First 1
    if ($line) { $line.Matches[0].Groups[1].Value } else { $null }
}

function Invoke-Build {
    Use-VisualStudio
    # Configured the first time, when another uniapi is asked for than the folder has, and every
    # time for a branch or tag (fetched again: main's newest); a pinned commit or a folder needs no
    # more.
    $configured = Get-ConfiguredUniapi
    $folder = $Uniapi -and (Test-Path -LiteralPath $Uniapi -PathType Container)
    $commit = $Uniapi -match '^[0-9a-fA-F]{40}$'
    if (-not (Test-Path (Join-Path $BuildDir 'build.ninja')) -or $configured -ne $Uniapi -or ($Uniapi -and -not $folder -and -not $commit)) {
        $tests = if ($Debug) { 'ON' } else { 'OFF' }
        $which = if (-not $Uniapi) { 'the pinned uniapi' } else { "uniapi: $Uniapi" }
        Step "Configure ($Config$(if ($Debug) { ', with the self-test' } else { ', no self-test' }); $which) in $BuildDir"
        Run cmake -S $Root -B $BuildDir -G Ninja "-DCMAKE_BUILD_TYPE=$Config" "-DKAAPLAY_TESTS=$tests" "-DKAAPLAY_UNIAPI=$Uniapi"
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

# A value of the build folder's CMake cache ($null: none).
function Get-CacheValue($name) {
    $line = Select-String -Path (Join-Path $BuildDir 'CMakeCache.txt') -Pattern "^$([regex]::Escape($name)):[A-Z]+=(.*)$" | Select-Object -First 1
    if ($line) { $line.Matches[0].Groups[1].Value } else { $null }
}

# UPX's latest release (asked of GitHub, downloaded once into build\tools\upx-<version>); offline,
# the newest already there, else one on PATH.
function Get-Upx {
    $tools = Join-Path $Root 'build\tools'
    try {
        $release = Invoke-RestMethod -Uri 'https://api.github.com/repos/upx/upx/releases/latest' -TimeoutSec 15
        $version = $release.tag_name.TrimStart('v')
        $exe = Join-Path $tools "upx-$version-win64\upx.exe"
        if (-not (Test-Path $exe)) {
            $asset = $release.assets | Where-Object { $_.name -eq "upx-$version-win64.zip" } | Select-Object -First 1
            if (-not $asset) { throw "no win64 build in UPX $version" }
            Step "Download UPX $version"
            New-Item -ItemType Directory -Force $tools | Out-Null
            $zip = Join-Path $tools $asset.name
            Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $zip
            Expand-Archive $zip -DestinationPath $tools -Force
            Remove-Item $zip
        }
        if (Test-Path $exe) { return $exe }
    } catch {
        Write-Host "UPX's latest release not reached ($($_.Exception.Message)): using one already here" -ForegroundColor Yellow
    }
    $cached = Get-ChildItem (Join-Path $tools 'upx-*-win64\upx.exe') -ErrorAction SilentlyContinue |
        Sort-Object { [version]($_.Directory.Name -replace '^upx-|-win64$') } | Select-Object -Last 1
    if ($cached) { return $cached.FullName }
    $onPath = Get-Command upx -ErrorAction SilentlyContinue
    if ($onPath) { return $onPath.Source }
    throw 'No UPX: neither its latest release (offline?) nor one in build\tools or on PATH'
}

# The release installed (cmake --install: the program, FFmpeg's DLLs, the Visual C++ runtime) into
# one folder with the licenses, kaaplay.exe and FFmpeg's DLLs packed with UPX, zipped.
function Invoke-Package {
    Invoke-Build
    $version = Get-CacheValue 'CMAKE_PROJECT_VERSION'
    $name = "KAAPlay-$version-windows-x64"
    $stage = Join-Path $BuildDir 'package'
    $folder = Join-Path $stage $name
    $zip = Join-Path $Root "build\$name.zip"
    Step "Package $zip"
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    Run cmake --install $BuildDir --prefix (Join-Path $stage 'install')
    New-Item -ItemType Directory -Force $folder | Out-Null
    Copy-Item (Join-Path $stage 'install\bin\*') $folder
    Copy-Item (Join-Path $Root 'LICENSE') (Join-Path $folder 'LICENSE.txt')
    # FFmpeg's folder: -DFFMPEG_ROOT's, or the one CMake downloaded (not in the cache).
    $ffmpegRoot = Get-CacheValue 'FFMPEG_ROOT'
    if (-not $ffmpegRoot) { $ffmpegRoot = Join-Path $BuildDir '_deps\ffmpeg_prebuilt-src' }
    $ffmpegLicense = Join-Path $ffmpegRoot 'LICENSE.txt'
    if (Test-Path $ffmpegLicense) { Copy-Item $ffmpegLicense (Join-Path $folder 'LICENSE-FFmpeg.txt') }
    else { Write-Host "No FFmpeg LICENSE.txt at ${ffmpegLicense}: add FFmpeg's license by hand" -ForegroundColor Yellow }
    # UPX at its default level (--best takes four times as long for 2 % less), the files side by
    # side; not the Visual C++ runtime's DLLs (Microsoft-signed: packing undoes the signature).
    $upx = Get-Upx
    Step "UPX ($(& $upx --version | Select-Object -First 1))"
    $packed = Get-ChildItem $folder -File | Where-Object { $_.Name -eq 'kaaplay.exe' -or $_.Name -match '^(av|sw)\w+-\d+\.dll$' }
    $jobs = $packed | ForEach-Object { Start-ThreadJob -ArgumentList $upx, $_.FullName { param($u, $f) & $u -q $f 2>&1; $LASTEXITCODE } }
    $results = $jobs | Wait-Job | Receive-Job
    $jobs | Remove-Job
    if ($results | Where-Object { $_ -is [int] -and $_ -ne 0 }) { throw "UPX failed: $($results -join ' ')" }
    if (Test-Path $zip) { Remove-Item -Force $zip }
    Compress-Archive -Path $folder -DestinationPath $zip -CompressionLevel Optimal
    Get-ChildItem $folder | ForEach-Object { Write-Host ("    {0,-24} {1,8:N1} MB" -f $_.Name, ($_.Length / 1MB)) }
    Write-Host ("    -> {0} ({1:N1} MB)" -f $zip, ((Get-Item $zip).Length / 1MB))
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
        'package' { Invoke-Package }
        default { throw "unknown action: $action (clean, build, test, run, package)" }
    }
}
