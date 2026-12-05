[CmdletBinding()]
param(
    [Parameter(Mandatory)]
    [ValidatePattern('^v?\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$')]
    [string]$Version,

    [switch]$SkipBuild,
    [switch]$Tests,
    [switch]$Force
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem

if ($SkipBuild -and $Tests) {
    throw '-SkipBuild and -Tests cannot be used together.'
}

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$BuildScript = Join-Path $PSScriptRoot 'build.ps1'
$BuildDirectory = Join-Path $ProjectRoot 'build\Release'
$PackageOutputDirectory = Join-Path $ProjectRoot 'build\packages'
$NormalizedVersion = $Version.TrimStart('v')
$PackageName = "CheekyRender-v$NormalizedVersion-win64"
$ZipPath = Join-Path $PackageOutputDirectory "$PackageName.zip"
$ChecksumPath = "$ZipPath.sha256"

if (-not $SkipBuild) {
    $BuildArguments = @{
        Configuration = 'Release'
    }
    if ($Tests) {
        $BuildArguments.Tests = $true
    }

    & $BuildScript @BuildArguments
    if ($LASTEXITCODE -ne 0) {
        throw "Release build failed with exit code $LASTEXITCODE."
    }
}

$RuntimeFiles = @(
    @{
        Source = Join-Path $ProjectRoot 'profiles\3.461.691.0\fh6-discovered-profile.ini'
        Destination = 'profiles\3.461.691.0\fh6-discovered-profile.ini'
    },
    @{
        Source = Join-Path $ProjectRoot 'profiles\3.461.691.0\fh6-history-profile.ini'
        Destination = 'profiles\3.461.691.0\fh6-history-profile.ini'
    },
    @{
        Source = Join-Path $BuildDirectory 'CheekyRender.exe'
        Destination = 'CheekyRender.exe'
    },
    @{
        Source = Join-Path $BuildDirectory 'CheekyRender.exe.config'
        Destination = 'CheekyRender.exe.config'
    },
    @{
        Source = Join-Path $BuildDirectory 'CheekyRender.Native.dll'
        Destination = 'CheekyRender.Native.dll'
    },
    @{
        Source = Join-Path $BuildDirectory 'dxgi.dll'
        Destination = 'dxgi.dll'
    },
    @{
        Source = Join-Path $BuildDirectory 'host\xrfb-openxr-host.exe'
        Destination = 'host\xrfb-openxr-host.exe'
    }
)

$AfwRuntime = Join-Path $BuildDirectory 'PDAFWPlugin.dll'
if (Test-Path -LiteralPath $AfwRuntime -PathType Leaf) {
    $RuntimeFiles += @{ Source = $AfwRuntime; Destination = 'PDAFWPlugin.dll' }
}
$FgRuntime = Join-Path $BuildDirectory 'host\nvngx_dlssg.dll'
if (Test-Path -LiteralPath $FgRuntime -PathType Leaf) {
    $RuntimeFiles += @(
        @{ Source = $FgRuntime; Destination = 'host\nvngx_dlssg.dll' },
        @{ Source = Join-Path $BuildDirectory 'host\licenses\NVIDIA-DLSS.txt';
           Destination = 'host\licenses\NVIDIA-DLSS.txt' }
    )
}

foreach ($RuntimeFile in $RuntimeFiles) {
    if (-not (Test-Path -LiteralPath $RuntimeFile.Source -PathType Leaf)) {
        throw "Required release file is missing: $($RuntimeFile.Source)"
    }
    if ((Get-Item -LiteralPath $RuntimeFile.Source).Length -eq 0) {
        throw "Required release file is empty: $($RuntimeFile.Source)"
    }
}

New-Item -ItemType Directory -Path $PackageOutputDirectory -Force |
    Out-Null

if ((Test-Path -LiteralPath $ZipPath) -and -not $Force) {
    throw "Package already exists: $ZipPath`nUse -Force to replace it."
}
if ((Test-Path -LiteralPath $ChecksumPath) -and -not $Force) {
    throw "Checksum already exists: $ChecksumPath`nUse -Force to replace it."
}

$ResolvedOutputDirectory = [System.IO.Path]::GetFullPath(
    $PackageOutputDirectory
)
$StagingRoot = Join-Path $ResolvedOutputDirectory (
    '.staging-' + [System.Guid]::NewGuid().ToString('N')
)
$PackageDirectory = Join-Path $StagingRoot $PackageName

try {
    New-Item -ItemType Directory -Path $PackageDirectory -Force |
        Out-Null

    foreach ($RuntimeFile in $RuntimeFiles) {
        $Destination = Join-Path $PackageDirectory $RuntimeFile.Destination
        $DestinationDirectory = Split-Path -Parent $Destination
        New-Item -ItemType Directory -Path $DestinationDirectory -Force |
            Out-Null
        Copy-Item -LiteralPath $RuntimeFile.Source -Destination $Destination
    }

    $Readme = @"
CheekyRender v$NormalizedVersion

Contents
--------
CheekyRender.exe              WPF launcher and control panel
CheekyRender.exe.config       .NET Framework application configuration
CheekyRender.Native.dll       Native lifecycle/settings support
PDAFWPlugin.dll               AFW runtime (when provided for the build)
dxgi.dll                      FH6 DXGI proxy installed by the launcher
host\xrfb-openxr-host.exe     OpenXR compositor host
host\nvngx_dlssg.dll         Optional NVIDIA AFR v3 DLSS-FG runtime
host\licenses\NVIDIA-DLSS.txt  NVIDIA runtime license (when bundled)
profiles\3.461.691.0\         Camera and native-history memory profiles

Installation
------------
1. Extract the entire folder to a permanent location.
2. Make sure your headset and preferred OpenXR runtime are ready.
3. Run CheekyRender.exe.
4. Select your Forza Horizon 6 installation if it is not detected.
5. Use "Start VR + FH6". The launcher verifies and deploys dxgi.dll.

Keep the folder layout intact. Do not move xrfb-openxr-host.exe beside
dxgi.dll, and do not manually combine CheekyRender with another dxgi.dll.

The launcher installs the bundled FH6 3.461.691.0 memory profiles into
%LOCALAPPDATA%\CheekyRender on first launch when each profile is missing.
Existing profiles are preserved. The proxy validates the game version and
memory locations before using them; other builds use normal discovery.

Uninstall
---------
Use "Uninstall Mod" in CheekyRender before deleting the extracted folder.

Requirement
-----------
Microsoft Visual C++ 2015-2022 Redistributable (x64)
https://aka.ms/vs/17/release/vc_redist.x64.exe
"@
    $ReadmePath = Join-Path $PackageDirectory 'README.txt'
    Set-Content -LiteralPath $ReadmePath -Value $Readme -Encoding utf8

    if ($Force) {
        if (Test-Path -LiteralPath $ZipPath) {
            Remove-Item -LiteralPath $ZipPath -Force
        }
        if (Test-Path -LiteralPath $ChecksumPath) {
            Remove-Item -LiteralPath $ChecksumPath -Force
        }
    }

    [System.IO.Compression.ZipFile]::CreateFromDirectory(
        $StagingRoot,
        $ZipPath,
        [System.IO.Compression.CompressionLevel]::Optimal,
        $false
    )

    $ExpectedEntries = @(
        $RuntimeFiles | ForEach-Object {
            "$PackageName/$($_.Destination.Replace('\', '/'))"
        }
    ) + @("$PackageName/README.txt")
    $Archive = [System.IO.Compression.ZipFile]::OpenRead($ZipPath)
    try {
        $ActualEntries = @(
            $Archive.Entries |
                Where-Object { -not $_.FullName.EndsWith('/') } |
                ForEach-Object { $_.FullName.Replace('\', '/') } |
                Sort-Object
        )
        $ExpectedEntries = @($ExpectedEntries | Sort-Object)
        if (Compare-Object $ExpectedEntries $ActualEntries) {
            throw 'The completed ZIP does not contain the expected files.'
        }
        foreach ($Entry in $Archive.Entries) {
            if (-not $Entry.FullName.EndsWith('/') -and $Entry.Length -eq 0) {
                throw "The completed ZIP contains an empty file: $($Entry.FullName)"
            }
        }
    } finally {
        $Archive.Dispose()
    }

    $Hash = Get-FileHash -LiteralPath $ZipPath -Algorithm SHA256
    "$($Hash.Hash.ToLowerInvariant())  $([System.IO.Path]::GetFileName($ZipPath))" |
        Set-Content -LiteralPath $ChecksumPath -Encoding ascii

    Write-Host ''
    Write-Host 'CheekyRender release package created:'
    Write-Host "  ZIP:    $ZipPath"
    Write-Host "  SHA256: $($Hash.Hash.ToLowerInvariant())"
    Write-Host "  Check:  $ChecksumPath"
} finally {
    $ResolvedStagingRoot = [System.IO.Path]::GetFullPath($StagingRoot)
    $RequiredPrefix = $ResolvedOutputDirectory +
        [System.IO.Path]::DirectorySeparatorChar
    if ($ResolvedStagingRoot.StartsWith(
            $RequiredPrefix,
            [System.StringComparison]::OrdinalIgnoreCase
        ) -and (Test-Path -LiteralPath $ResolvedStagingRoot)) {
        Remove-Item -LiteralPath $ResolvedStagingRoot -Recurse -Force
    }
}
