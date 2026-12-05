[CmdletBinding()]
param(
    [string]$LauncherPath = (Join-Path $PSScriptRoot '..\build\Release\CheekyRender.exe'),
    [switch]$ProducerTimeline
)

# Reuse the existing capture pipeline, but save steady scenes without an event.
& (Join-Path $PSScriptRoot 'Start-FlashCapture.ps1') `
    -LauncherPath $LauncherPath -ProducerTimeline:$ProducerTimeline -ContinuousStereo
