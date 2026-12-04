@echo off
rem uninstall.bat [--config]: removes what install.bat installed: the layer's registration with the Vulkan loader, its files
rem in %LOCALAPPDATA%\z12rays (with the caches and the Python install.bat may have downloaded there), the in-game switch mod and
rem the files the module and the mod keep in the game's user folder. Your settings (z12rays.conf, the in-game menu's z12rays_settings.txt) stay unless you pass --config.
rem Close the game first.
setlocal EnableExtensions DisableDelayedExpansion
set "DEST=%LOCALAPPDATA%\z12rays"
set "KEY=HKCU\Software\Khronos\Vulkan\ImplicitLayers"
if not "%~1"=="" if /i not "%~1"=="--config" (echo unknown argument: %1 & exit /b 1)
set "USERDIR=%LOCALAPPDATA%\BeamNG\BeamNG.drive\current\"
if exist "%DEST%\z12rays.conf" for /f "usebackq tokens=1,* delims==" %%a in (`findstr /b /c:"game_user_dir=" "%DEST%\z12rays.conf"`) do set "USERDIR=%%b"

reg delete "%KEY%" /v "%DEST%\VkLayer_Z12RAYS.json" /f >nul 2>&1
rem (the machine-wide list too, where install.bat run as administrator also registered it: needs administrator rights)
reg delete "HKLM\Software\Khronos\Vulkan\ImplicitLayers" /v "%DEST%\VkLayer_Z12RAYS.json" /f >nul 2>&1
if exist "%DEST%\VkLayer_Z12RAYS.dll" del /q "%DEST%\VkLayer_Z12RAYS.dll" >nul 2>&1
if exist "%DEST%\VkLayer_Z12RAYS.dll" (
    rem (the game has the layer loaded: registered again, so nothing is half removed)
    reg add "%KEY%" /v "%DEST%\VkLayer_Z12RAYS.json" /t REG_DWORD /d 0 /f >nul
    echo BeamNG.drive is still running with the layer: close it and run uninstall.bat again.
    goto done
)
del /q "%DEST%\VkLayer_Z12RAYS.json" "%DEST%\z12rays-rt.dll" "%DEST%\*.spv" "%DEST%\*.old" "%DEST%\*.new" "%DEST%\z12rays.log" >nul 2>&1
for %%D in (fwd cache python) do if exist "%DEST%\%%D" rmdir /s /q "%DEST%\%%D"
for /d %%D in ("%DEST%\stage-*") do rmdir /s /q "%%D"
for %%F in (mods\z12rays-rt.zip z12rays_live.json z12rays_live.json.tmp z12rays_config.json z12rays_config.json.tmp z12rays_rt_mode.txt z12rays_debug_view.txt z12rays_debug_request.txt z12rays_menu_seen.txt) do (
    if exist "%USERDIR%%%F" del /q "%USERDIR%%%F" >nul 2>&1
)
if /i "%~1"=="--config" (
    del /q "%DEST%\z12rays.conf" >nul 2>&1
    if exist "%USERDIR%z12rays_settings.txt" del /q "%USERDIR%z12rays_settings.txt" >nul 2>&1
    rmdir "%DEST%" >nul 2>&1
)
echo Ray tracing for BeamNG.drive is removed.

:done
setlocal EnableDelayedExpansion
set "CL=!CMDCMDLINE!"
if /i not "!CL:%~nx0=!"=="!CL!" pause
endlocal
exit /b 0
