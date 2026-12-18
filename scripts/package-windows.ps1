# ---------------------------------------------------------------------------
# Build the Kantoku Windows release payload and compile the Inno Setup
# installer.
#
#   powershell -ExecutionPolicy Bypass -File scripts\package-windows.ps1
#
# Produces:
#   dist\win64\                  staged binaries (kantoku.exe, kantoku-cli.exe, ...)
#   dist\*.exe                   the setup executable
#
# The release binaries are linked with the static MSVC runtime so the
# installer does not need to ship the VC++ Redistributable. The WebView2
# Runtime is still required by the GUI and is checked by the installer.
# ---------------------------------------------------------------------------
[CmdletBinding()]
param(
    # CMake build directory used for the release binaries.
    [string]$BuildDir = '',

    [ValidateSet('Debug', 'Release', 'RelWithDebInfo', 'MinSizeRel')]
    [string]$Configuration = 'Release',

    # Path to ISCC.exe. Auto-detected when omitted.
    [string]$IsccPath = '',

    # Reuse the binaries already present in $BuildDir.
    [switch]$SkipBuild,

    # Explicit product version. Defaults to the version in CMakeLists.txt.
    [string]$Version = ''
)

$ErrorActionPreference = 'Stop'

$ScriptDir = $PSScriptRoot
$RootDir = (Resolve-Path (Join-Path $ScriptDir '..')).Path
if (-not $BuildDir) {
    $BuildDir = Join-Path $RootDir 'build\installer'
}
$BuildDir = [System.IO.Path]::GetFullPath($BuildDir)

$StageDir = Join-Path $RootDir 'dist\win64'
$OutputDir = Join-Path $RootDir 'dist'
$IssFile = Join-Path $RootDir 'installer\Kantoku.iss'

function Find-Iscc {
    param([string]$Explicit)

    if ($Explicit) {
        if (-not (Test-Path -LiteralPath $Explicit)) {
            throw "ISCC.exe was not found at '$Explicit'."
        }
        return (Resolve-Path -LiteralPath $Explicit).Path
    }

    if ($env:INNO_SETUP_ISCC -and (Test-Path -LiteralPath $env:INNO_SETUP_ISCC)) {
        return (Resolve-Path -LiteralPath $env:INNO_SETUP_ISCC).Path
    }

    $candidates = @()
    if ($env:LOCALAPPDATA) {
        $candidates += Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe'
    }
    if (${env:ProgramFiles(x86)}) {
        $candidates += Join-Path ${env:ProgramFiles(x86)} 'Inno Setup 6\ISCC.exe'
    }
    if ($env:ProgramFiles) {
        $candidates += Join-Path $env:ProgramFiles 'Inno Setup 6\ISCC.exe'
    }

    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return (Resolve-Path -LiteralPath $candidate).Path
        }
    }

    $command = Get-Command ISCC.exe -ErrorAction SilentlyContinue
    if ($command) {
        return $command.Source
    }

    throw 'ISCC.exe was not found. Install Inno Setup 6 or pass -IsccPath.'
}

function Get-ProductVersion {
    if ($Version) {
        return $Version
    }
    $cmakeLists = Get-Content -LiteralPath (Join-Path $RootDir 'CMakeLists.txt') -Raw
    if ($cmakeLists -match 'project\s*\(\s*Kantoku\s+VERSION\s+([0-9]+(?:\.[0-9]+)*)') {
        return $Matches[1]
    }
    return '0.0.6'
}

function Find-Artifact {
    param([string]$FileName)

    $candidates = @(
        (Join-Path $BuildDir "$Configuration\$FileName"),
        (Join-Path $BuildDir $FileName),
        (Join-Path $BuildDir "src\gui\$Configuration\$FileName"),
        (Join-Path $BuildDir "src\gui\$FileName")
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) {
            return $candidate
        }
    }
    throw "Build artifact '$FileName' was not found under '$BuildDir'. Run without -SkipBuild first."
}

$iscc = Find-Iscc -Explicit $IsccPath
$productVersion = Get-ProductVersion

if (-not $SkipBuild) {
    Write-Host "==> Configuring CMake in $BuildDir"
    $configureArgs = @('-S', $RootDir, '-B', $BuildDir)
    if (-not (Test-Path -LiteralPath (Join-Path $BuildDir 'CMakeCache.txt'))) {
        $configureArgs += @('-G', 'Visual Studio 17 2022', '-A', 'x64')
    }
    $configureArgs += @(
        '-DKANTOKU_ENABLE_GUI=ON',
        '-DKANTOKU_ENABLE_PTY=ON',
        '-DKANTOKU_STATIC_MSVC_RUNTIME=ON'
    )
    & cmake @configureArgs
    if ($LASTEXITCODE -ne 0) {
        throw "CMake configuration failed with exit code $LASTEXITCODE."
    }

    Write-Host "==> Building Kantoku ($Configuration)"
    & cmake --build $BuildDir --config $Configuration --target kantoku-cli ktk kantoku kantoku-replay
    if ($LASTEXITCODE -ne 0) {
        throw "CMake build failed with exit code $LASTEXITCODE."
    }
}

Write-Host "==> Staging release payload in $StageDir"
if (Test-Path -LiteralPath $StageDir) {
    Remove-Item -LiteralPath $StageDir -Recurse -Force
}
New-Item -ItemType Directory -Path $StageDir -Force | Out-Null

$guiExe = Find-Artifact 'kantoku.exe'
Copy-Item -LiteralPath $guiExe -Destination $StageDir
Copy-Item -LiteralPath (Find-Artifact 'kantoku-cli.exe') -Destination $StageDir
Copy-Item -LiteralPath (Find-Artifact 'ktk.exe') -Destination $StageDir
$guiPlugins = Join-Path (Split-Path -Parent $guiExe) 'plugins'
if (Test-Path -LiteralPath $guiPlugins) {
    Copy-Item -LiteralPath $guiPlugins -Destination $StageDir -Recurse -Force
    Get-ChildItem -LiteralPath (Join-Path $StageDir 'plugins') -Recurse -File |
        Where-Object { $_.Extension -in '.pdb', '.lib', '.exp', '.ilk' } |
        Remove-Item -Force
}
foreach ($helper in @('free-llm-list.exe', 'awesome-free-ai-apis.exe', 'predefined-ai-apis.exe')) {
    Copy-Item -LiteralPath (Find-Artifact $helper) -Destination $StageDir
}
Copy-Item -LiteralPath (Join-Path $RootDir 'config/builtin-providers.json') -Destination $StageDir
Copy-Item -LiteralPath (Join-Path $RootDir 'config/local-llm-apis.json') -Destination $StageDir
$replay = @(
    (Join-Path $BuildDir "$Configuration\kantoku-replay.exe"),
    (Join-Path $BuildDir 'kantoku-replay.exe')
) | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if ($replay) {
    Copy-Item -LiteralPath $replay -Destination $StageDir
}
Copy-Item -LiteralPath (Join-Path $RootDir 'LICENSE') -Destination $StageDir
$skills = Join-Path $RootDir 'skills'
if (Test-Path -LiteralPath $skills) {
    Copy-Item -LiteralPath $skills -Destination $StageDir -Recurse -Force
}
$misc = Join-Path $RootDir 'misc'
if (Test-Path -LiteralPath $misc) {
    Copy-Item -LiteralPath $misc -Destination $StageDir -Recurse -Force
}

New-Item -ItemType Directory -Path $OutputDir -Force | Out-Null

Write-Host "==> Compiling installer with $iscc"
& $iscc "/DAppVersion=$productVersion" "/DReleaseDir=$StageDir" "/DOutputDir=$OutputDir" $IssFile
if ($LASTEXITCODE -ne 0) {
    throw "ISCC failed with exit code $LASTEXITCODE."
}

$setup = Get-ChildItem -LiteralPath $OutputDir -Filter '*.exe' |
    Sort-Object LastWriteTime -Descending |
    Select-Object -First 1
if ($setup) {
    Write-Host ''
    Write-Host "Installer: $($setup.FullName)"
} else {
    throw "ISCC succeeded but no setup executable was found in '$OutputDir'."
}
