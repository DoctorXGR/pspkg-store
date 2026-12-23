@echo off
setlocal
cd /d "%~dp0"
where node >nul 2>nul
if errorlevel 1 (
  echo Node is not on PATH. Install Node 22+ and run this again.
  pause
  exit /b 1
)
node server.mjs
echo.
echo Store stopped.
pause
