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

set "PYFILE=%TEMP%\z12rays-python-%RANDOM%%RANDOM%.txt"
powershell -NoProfile -ExecutionPolicy Bypass -File "%HERE%tools\get-python.ps1" -Out "%PYFILE%" %YES%
if errorlevel 1 goto failed
if not exist "%PYFILE%" goto failed
set /p PY=<"%PYFILE%"
del "%PYFILE%" >nul 2>&1
"%PY%" -X utf8 "%HERE%tools\install-windows.py" %ARGS%
if errorlevel 1 goto failed
call :wait
exit /b 0

:failed
echo.
echo The installation did not finish (see above).
call :wait
exit /b 1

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
