@echo off
setlocal
if "%~1"=="" (
  echo Drag a full pipeline capture ZIP onto this .cmd file, or run it with a ZIP path.
  pause
  exit /b 1
)
set "SCRIPT=%~dp0afw_edge_diagnostics.py"
set "OUT=%~dpn1-edge-diagnostic"
py -m pip show numpy pillow >nul 2>&1 || (echo Requires numpy and pillow. Run: py -m pip install numpy pillow & pause & exit /b 1)
py "%SCRIPT%" "%~1" --output "%OUT%"
if errorlevel 1 (echo Diagnostic failed & pause & exit /b 1)
echo.
echo Wrote: %OUT%
pause
