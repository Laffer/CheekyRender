[CmdletBinding()]
param(
    [ValidateSet('Debug', 'Release', 'RelWithDebInfo')]
    [string]$Configuration = 'Release',
    [switch]$Clean,
    [switch]$Tests,
    [switch]$NativeHistoryTrace,
    [switch]$ObjectHistoryTrace,
    [switch]$NativeMotionTrace,
    [switch]$AfwHistoryTrace,
    [switch]$GpuCrashDiagnostics
)

$ErrorActionPreference = 'Stop'

# Some Windows environments can contain both `Path` and `PATH`. MSBuild
# treats environment-variable names case-insensitively and fails while
# launching CL.exe when both entries are present. PowerShell's environment
# provider removes the duplicate reliably; the .NET environment API does not.
$TaskPath = $env:Path
Remove-Item Env:PATH -ErrorAction SilentlyContinue
$env:Path = $TaskPath

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$BuildDirectory = Join-Path $ProjectRoot 'build'
$TestSetting = if ($Tests) { 'ON' } else { 'OFF' }
$NativeHistoryTraceSetting = if ($NativeHistoryTrace) { 'ON' } else { 'OFF' }
$ObjectHistoryTraceSetting = if ($ObjectHistoryTrace) { 'ON' } else { 'OFF' }
$NativeMotionTraceSetting = if ($NativeMotionTrace) { 'ON' } else { 'OFF' }
$AfwHistoryTraceSetting = if ($AfwHistoryTrace) { 'ON' } else { 'OFF' }
$GpuCrashDiagnosticsSetting = if ($GpuCrashDiagnostics) { 'ON' } else { 'OFF' }
$VsWhere = Join-Path ${env:ProgramFiles(x86)} `
    'Microsoft Visual Studio\Installer\vswhere.exe'

$ResolvedBuildDirectory = [System.IO.Path]::GetFullPath($BuildDirectory)
$LauncherProcesses = Get-Process -Name 'CheekyRender','CheekyRender.WPF','CheekyRender.Controller','xrfb-launcher' `
    -ErrorAction SilentlyContinue | Where-Object {
        try {
            $LauncherExecutable = $_.Path
            $LauncherExecutable -and [System.IO.Path]::GetFullPath(
                $LauncherExecutable
            ).StartsWith(
                $ResolvedBuildDirectory +
                    [System.IO.Path]::DirectorySeparatorChar,
                [System.StringComparison]::OrdinalIgnoreCase
            )
        } catch {
            $false
        }
    }

foreach ($LauncherProcess in $LauncherProcesses) {
    Write-Host "Closing running CheekyRender launcher (PID $($LauncherProcess.Id))..."
    try {
        $null = $LauncherProcess.CloseMainWindow()
        if (-not $LauncherProcess.WaitForExit(3000)) {
            Write-Host "Launcher did not close promptly; stopping PID $($LauncherProcess.Id)."
            Stop-Process -Id $LauncherProcess.Id -Force -ErrorAction Stop
            Wait-Process -Id $LauncherProcess.Id -ErrorAction SilentlyContinue
        }
    } catch [System.InvalidOperationException] {
        # The launcher exited between process discovery and the close request.
    }
}

if (-not (Test-Path -LiteralPath $VsWhere)) {
    throw 'Visual Studio Installer (vswhere.exe) was not found.'
}

$InstallPath = & $VsWhere `
    -latest `
    -version '[17.0,19.0)' `
    -products '*' `
    -requires 'Microsoft.VisualStudio.Component.VC.Tools.x86.x64' `
    -property installationPath

if (-not $InstallPath) {
    throw 'Visual Studio 2022 or 2026 C++ Build Tools were not found.'
}

$VsMajor = (& $VsWhere -path $InstallPath -property catalog_productLineVersion)
$Generator = if ($VsMajor -eq '18') { 'Visual Studio 18 2026' } else { 'Visual Studio 17 2022' }

$CMake = Join-Path $InstallPath `
    'Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'

if (-not (Test-Path -LiteralPath $CMake)) {
    throw "CMake was not found under $InstallPath."
}

# Clean compiled outputs without deleting cached SDKs, OpenXR sources, runtime
# downloads, logs, or packages kept under build/.
if ($Clean -and (Test-Path -LiteralPath (Join-Path $BuildDirectory 'CMakeCache.txt'))) {
    & $CMake --build $BuildDirectory --config $Configuration --target clean
    if ($LASTEXITCODE -ne 0) { throw 'Native clean failed.' }
}

# Prefer an installed SDK; the system dotnet may contain runtimes only.
$DotnetCandidates = @()
$DotnetCommand = Get-Command dotnet -ErrorAction SilentlyContinue
if ($DotnetCommand) { $DotnetCandidates += $DotnetCommand.Source }
$DotnetCandidates += (Join-Path $BuildDirectory 'tools\dotnet\dotnet.exe')
$Dotnet = $null
foreach ($DotnetCandidate in $DotnetCandidates) {
    if (-not (Test-Path -LiteralPath $DotnetCandidate)) { continue }
    $SdkList = & $DotnetCandidate --list-sdks 2>$null
    if ($LASTEXITCODE -eq 0 -and $SdkList) { $Dotnet = $DotnetCandidate; break }
}
if (-not $Dotnet) {
    throw 'A .NET SDK is required to build the WPF launcher. Install one or provide build/tools/dotnet/dotnet.exe.'
}
$OpenXrSource = Join-Path $BuildDirectory '_deps\openxr_sdk-src'
$DependencyArguments = @()
if (Test-Path -LiteralPath (Join-Path $OpenXrSource 'CMakeLists.txt')) {
    $DependencyArguments += "-DFETCHCONTENT_SOURCE_DIR_OPENXR_SDK=$OpenXrSource"
}

& $CMake `
    -S $ProjectRoot `
    -B $BuildDirectory `
    -G $Generator `
    -A x64 `
    "-DXRFB_BUILD_TESTS=$TestSetting" `
    "-DXRFB_BUILD_DXGI_DIAGNOSTICS=$TestSetting" `
    "-DXRFB_NATIVE_HISTORY_TRACE=$NativeHistoryTraceSetting" `
    "-DXRFB_OBJECT_HISTORY_TRACE=$ObjectHistoryTraceSetting" `
    "-DXRFB_NATIVE_MOTION_TRACE=$NativeMotionTraceSetting" `
    "-DXRFB_AFW_HISTORY_TRACE=$AfwHistoryTraceSetting" `
    "-DXRFB_GPU_CRASH_DIAGNOSTICS=$GpuCrashDiagnosticsSetting" `
    @DependencyArguments

if ($LASTEXITCODE -ne 0) {
    throw "CMake configure failed with exit code $LASTEXITCODE."
}

& $CMake `
    --build $BuildDirectory `
    --config $Configuration `
    --parallel

if ($LASTEXITCODE -ne 0) {
    throw "Build failed with exit code $LASTEXITCODE."
}

$UiProject = Join-Path $ProjectRoot 'apps\wpf-launcher\CheekyRender.WpfLauncher.csproj'
$UiConfiguration = if ($Configuration -eq 'Debug') { 'Debug' } else { 'Release' }
$ManagedArguments = @('build', $UiProject, '-c', $UiConfiguration, '--nologo')
if ($Clean) { $ManagedArguments += '-t:Rebuild' }
& $Dotnet @ManagedArguments
if ($LASTEXITCODE -ne 0) { throw "WPF launcher build failed with exit code $LASTEXITCODE." }
$UiOutput = Join-Path $ProjectRoot "apps\wpf-launcher\bin\$UiConfiguration\net48"
$OutputDirectory = Join-Path $BuildDirectory $Configuration
foreach ($UiFile in @('CheekyRender.exe', 'CheekyRender.exe.config', 'CheekyRender.pdb')) {
    $UiSource = Join-Path $UiOutput $UiFile
    if (-not (Test-Path -LiteralPath $UiSource)) { throw "Managed build output missing: $UiSource" }
    Copy-Item -LiteralPath $UiSource -Destination (Join-Path $OutputDirectory $UiFile) -Force
}
foreach ($RequiredFile in @('CheekyRender.exe', 'CheekyRender.exe.config', 'CheekyRender.Native.dll', 'dxgi.dll', 'host\xrfb-openxr-host.exe')) {
    if (-not (Test-Path -LiteralPath (Join-Path $OutputDirectory $RequiredFile))) {
        throw "Required application output missing: $RequiredFile"
    }
}
# Remove obsolete entry points only inside the verified build directory.
foreach ($OldFile in @('CheekyRender.WPF.exe','CheekyRender.WPF.exe.config','CheekyRender.WPF.pdb',
    'CheekyRender.Controller.exe','CheekyRender.Controller.pdb','xrfb-launcher.exe')) {
    $OldPath = Join-Path $OutputDirectory $OldFile
    if (Test-Path -LiteralPath $OldPath) { Remove-Item -LiteralPath $OldPath -Force }
}

if ($Tests) {
    & $CMake `
        --build $BuildDirectory `
        --config $Configuration `
        --target RUN_TESTS

    if ($LASTEXITCODE -ne 0) {
        throw "Tests failed with exit code $LASTEXITCODE."
    }
}

if ($Tests) {
    Write-Host "CheekyRender $Configuration build and tests succeeded."
} else {
    Write-Host "CheekyRender $Configuration production build succeeded."
}

Write-Host "Run: $(Join-Path $OutputDirectory 'CheekyRender.exe')"
Write-Host 'Includes WPF UI, native support DLL, DXGI proxy, OpenXR host, and configured runtimes.'
