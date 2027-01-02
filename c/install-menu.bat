@echo off
setlocal
for /f "tokens=2 delims=:" %%c in ('chcp') do set "OLDCP=%%c"
chcp 65001 >nul

set "EXE=%~dp0explorer-tree.exe"
set "ROOT=HKCU\Software\Classes"
set "FAILED="

if not exist "%EXE%" (
    echo explorer-tree.exe not found. Run build.bat first.
    set "FAILED=1"
    goto end
)

call :add "Directory"
call :add "Directory\Background"
call :add "Drive"

if defined FAILED (echo Failed to add the menu.) else (echo Menu added.)

:end
chcp %OLDCP% >nul
pause
if defined FAILED exit /b 1
exit /b 0

rem "%%V\." : a trailing "C:\" would escape the closing quote, so end with a dot
:add
set "KEY=%ROOT%\%~1\shell\ExplorerTree"
reg add "%KEY%" /ve /d "explorer 에서 열기" /f >nul || set "FAILED=1"
reg add "%KEY%" /v Icon /d "%SystemRoot%\System32\shell32.dll,3" /f >nul || set "FAILED=1"
reg add "%KEY%\command" /ve /d "\"%EXE%\" \"%%V\.\"" /f >nul || set "FAILED=1"
exit /b
