@echo off
setlocal
set "ROOT=HKCU\Software\Classes"
set "FAILED="

call :remove "Directory"
call :remove "Directory\Background"
call :remove "Drive"

if defined FAILED (echo Failed to remove the menu.) else (echo Menu removed.)
pause
if defined FAILED exit /b 1
exit /b 0

:remove
set "KEY=%ROOT%\%~1\shell\ExplorerTree"
reg query "%KEY%" >nul 2>nul || exit /b
reg delete "%KEY%" /f >nul || set "FAILED=1"
exit /b
