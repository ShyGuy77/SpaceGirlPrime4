@echo off
setlocal
rem MP4ReCOMP Emergency Rollback (REL-01E)
rem Works even if mp4recomp.exe or bundled Python cannot start (e.g. after a power loss mid-update).
rem Preserves save\, larecomp.ini, cache\, fonts\, mods\, screenshots\, prepare\game\, and optional DLAA files.

set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "SCRIPT=%ROOT%\tools\emergency-rollback.ps1"
if not exist "%SCRIPT%" (
    set "SCRIPT=%ROOT%\prepare\rollback\previous\files\tools\emergency-rollback.ps1"
)
if not exist "%SCRIPT%" (
    echo [MP4ReCOMP Emergency Rollback] ERROR: rollback script not found.
    echo Ensure this file is inside your MP4ReCOMP folder and that a rollback backup exists.
    if /I not "%~1"=="--quiet" if /I not "%~1"=="-Quiet" pause
    exit /b 1
)

set "PSARGS="
set "INTERACTIVE=1"
:parse_args
if "%~1"=="" goto run_ps
if /I "%~1"=="--quiet" (
    set "INTERACTIVE=0"
    set "PSARGS=%PSARGS% -Quiet"
) else if /I "%~1"=="-Quiet" (
    set "INTERACTIVE=0"
    set "PSARGS=%PSARGS% -Quiet"
) else if /I "%~1"=="--relaunch" (
    set "PSARGS=%PSARGS% -Relaunch"
) else if /I "%~1"=="-Relaunch" (
    set "PSARGS=%PSARGS% -Relaunch"
) else if /I "%~1"=="--wait-pid" (
    set "PSARGS=%PSARGS% -WaitPid %~2"
    shift
) else if /I "%~1"=="-WaitPid" (
    set "PSARGS=%PSARGS% -WaitPid %~2"
    shift
)
shift
goto parse_args

:run_ps
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%SCRIPT%" -InstallDir "%ROOT%" %PSARGS%
set "RC=%ERRORLEVEL%"
if "%INTERACTIVE%"=="1" (
    echo.
    if "%RC%"=="0" (
        echo Rollback finished. You can now start mp4recomp.exe.
    ) else (
        echo Rollback stopped with exit code %RC%. See prepare\status\update.log for details.
    )
    pause
)
exit /b %RC%
