@echo off
rem install.bat [--game DIR] [--user DIR] [--dxc PATH] [--yes]: installs ray tracing for BeamNG.drive (its Vulkan renderer)
rem for the current user, with no administrator rights. Double-click it, or run it in a terminal with options:
rem   --game DIR   the BeamNG.drive install (default: found in your Steam libraries)
rem   --user DIR   the game's user folder (default: %LOCALAPPDATA%\BeamNG\BeamNG.drive\current)
rem   --dxc PATH   another dxc.exe for the kernels (default: the game's own shader compiler, nothing is downloaded)
rem   --yes        download Python without asking, if it is needed
rem The shader tools need Python 3.8 or newer: when there is none, it offers to download python.org's embeddable Python
rem (13 MB, checked against python.org's SHA-256) into %LOCALAPPDATA%\z12rays\python. The work is done by tools\install-windows.py.
setlocal EnableExtensions DisableDelayedExpansion
set "HERE=%~dp0"
set "YES="
set "ARGS="
:args
if "%~1"=="" goto args_done
if /i "%~1"=="--help" goto help
if /i "%~1"=="-h" goto help
if /i "%~1"=="--yes" (set "YES=-Yes") else (set ARGS=%ARGS% %1)
shift
goto args
:args_done
if not exist "%HERE%tools\install-windows.py" goto not_extracted
rem (UTF-8 while it runs: the Python path comes back in a file, and a user name with accents in it was garbled in the
rem console's own code page; the code page is put back at the end)
for /f "tokens=2 delims=:." %%c in ('chcp') do set "OLDCP=%%c"
chcp 65001 >nul

set "PYFILE=%TEMP%\z12rays-python-%RANDOM%%RANDOM%.txt"
powershell -NoProfile -ExecutionPolicy Bypass -File "%HERE%tools\get-python.ps1" -Out "%PYFILE%" %YES%
if errorlevel 1 goto failed
if not exist "%PYFILE%" goto failed
set /p PY=<"%PYFILE%"
del "%PYFILE%" >nul 2>&1
"%PY%" -X utf8 "%HERE%tools\install-windows.py" %ARGS%
if errorlevel 1 goto failed
set "RC=0"
goto finish

:failed
echo.
echo The installation did not finish (see above).
set "RC=1"
goto finish

:not_extracted
rem (Windows runs a script double-clicked inside a zip from a temporary copy of that one file: the rest is not there)
echo install.bat cannot find the rest of the release beside it (%HERE%tools).
echo Extract the whole zip first: right-click it, choose Extract All, then run install.bat in the extracted folder.
set "RC=1"

:finish
if defined OLDCP chcp %OLDCP% >nul
call :wait
exit /b %RC%

:help
echo install.bat [--game DIR] [--user DIR] [--dxc PATH] [--yes]: installs ray tracing for BeamNG.drive's Vulkan renderer
echo for the current user (no administrator rights needed).
echo   --game DIR   the BeamNG.drive install (default: found in your Steam libraries)
echo   --user DIR   the game's user folder (default: %%LOCALAPPDATA%%\BeamNG\BeamNG.drive\current)
echo   --dxc PATH   another dxc.exe for the kernels (default: the game's own shader compiler; nothing is downloaded)
echo   --yes        download Python without asking, if it is needed (13 MB from python.org, checked)
exit /b 0

:wait
rem (a double-clicked script's window closes when it ends: wait for a key there, not in a terminal)
setlocal EnableDelayedExpansion
set "CL=!CMDCMDLINE!"
if /i not "!CL:%~nx0=!"=="!CL!" pause
endlocal
exit /b 0
