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
& (Join-Path $PSScriptRoot 'scripts\build.ps1') @PSBoundParameters
exit $LASTEXITCODE
