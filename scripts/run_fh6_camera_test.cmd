@echo off
title CheekyRender FH6 Driver Camera Test
echo Refocus FH6 now. The Driver yaw + lateral sweep starts in 5 seconds...
timeout /t 5 /nobreak >nul
"%~dp0xrfb-host.exe" --mode mono --camera-test-yaw-sweep 30 --camera-test-seconds 12
if errorlevel 1 pause
