[CmdletBinding()]
param(
    [string]$LauncherPath = (Join-Path $PSScriptRoot '..\build\Release\CheekyRender.exe'),
    [switch]$ProducerTimeline,
    [switch]$ContinuousStereo
)

$ErrorActionPreference = 'Stop'
$CaptureLauncher = (Resolve-Path -LiteralPath $LauncherPath).Path
$ExistingCaptureProcesses = Get-Process -Name 'CheekyRender','xrfb-launcher','xrfb-openxr-host' -ErrorAction SilentlyContinue
if ($ExistingCaptureProcesses) {
    throw 'Close CheekyRender and its VR host first, then run this script again. The new host must inherit the capture setting.'
}
$CaptureRoot = Join-Path (Split-Path -Parent $CaptureLauncher) 'Logs\FlashCapture'
$CaptureDirectory = Join-Path $CaptureRoot (Get-Date -Format 'yyyyMMdd-HHmmss-fff')
$null = New-Item -ItemType Directory -Path $CaptureDirectory -Force
$PreviousCaptureSetting = $env:XRFB_FLASH_CAPTURE
$PreviousTimelineSetting = $env:XRFB_FLASH_CAPTURE_TIMELINE
$PreviousStereoSetting = $env:XRFB_STEREO_CAPTURE
try {
    $env:XRFB_FLASH_CAPTURE = $CaptureDirectory
    $env:XRFB_FLASH_CAPTURE_TIMELINE = if ($ProducerTimeline) { '1' } else { '0' }
    $env:XRFB_STEREO_CAPTURE = if ($ContinuousStereo) { '1' } else { '0' }
    Start-Process -FilePath $CaptureLauncher -WorkingDirectory (Split-Path -Parent $CaptureLauncher) -WindowStyle Normal
} finally {
    if ($null -eq $PreviousStereoSetting) {
        Remove-Item Env:XRFB_STEREO_CAPTURE -ErrorAction SilentlyContinue
    } else {
        $env:XRFB_STEREO_CAPTURE = $PreviousStereoSetting
    }
    if ($null -eq $PreviousTimelineSetting) {
        Remove-Item Env:XRFB_FLASH_CAPTURE_TIMELINE -ErrorAction SilentlyContinue
    } else {
        $env:XRFB_FLASH_CAPTURE_TIMELINE = $PreviousTimelineSetting
    }
    if ($null -eq $PreviousCaptureSetting) {
        Remove-Item Env:XRFB_FLASH_CAPTURE -ErrorAction SilentlyContinue
    } else {
        $env:XRFB_FLASH_CAPTURE = $PreviousCaptureSetting
    }
}
Write-Host "Capture launcher started. Start VR; an already running game can stay open."
Write-Host "Capture runs for 180 seconds from the first driving frame."
Write-Host "Heavy producer timeline requested: $ProducerTimeline"
if ($ContinuousStereo) {
    Write-Host 'Continuous stereo: saves four-plane images at up to 10 Hz regardless of events.'
    Write-Host 'Images, frames.csv and luminance.f32 are in each host instance/continuous folder.'
}
Write-Host "Results: $CaptureDirectory"
Write-Host 'Normal launches stay unchanged; no persistent setting was written.'
