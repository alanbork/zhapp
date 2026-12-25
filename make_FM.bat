@echo off
setlocal
rem File-manager (ZHAPP_FILE_MANAGER=1) build entry point. Mirrors make.bat:
rem initialize the WDK environment, restore this project directory, build the
rem flag configuration, save it aside as zhapp-fm.exe, then rebuild the base
rem zhapp.exe so the tree is left in the normal base state.

if defined BASEDIR goto have_wdk
set "WDK_ROOT=C:\WinDDK7600.16385.1"

call %WDK_ROOT%\bin\setenv.bat %WDK_ROOT% fre x64 WIN7 no_oacr
if errorlevel 1 exit /b 1

rem setenv.bat changes the current directory, so restore this project folder.
cd /d "%~dp0"
if errorlevel 1 exit /b 1

:have_wdk
rem Forwarded args, minus the harness run words (go/run): those launch the
rem final base binary only, since a running FM exe would lock zhapp.exe and
rem fail the base rebuild's promotion.
set "FWD="
set "WANTGO="
set "CLEAN=-cZ"
:scan
if "%~1"=="" goto scanned
if /i "%~1"=="go" (
  set "WANTGO=go"
  shift
  goto scan
)
if /i "%~1"=="run" (
  set "WANTGO=go"
  shift
  goto scan
)
echo %~1| findstr /r /c:"^[-/].*[cC]" >nul
if not errorlevel 1 set "CLEAN="
set "FWD=%FWD% %1"
shift
goto scan
:scanned
rem An env-define flip does not invalidate WDK objects (the harness only
rem auto-cleans on #NAME flips), so CLEAN forces -cZ unless the caller
rem already passed a clean flag.

if not exist "..\b.py" (
  echo [make_FM] ..\b.py not found - the flag build needs the harness for promotion.
  exit /b 1
)

rem Flag build.
python scripts\bump_build.py
if errorlevel 1 exit /b 1
set "ZHAPP_FILE_MANAGER=1"
python ..\b.py %CLEAN%%FWD%
if errorlevel 1 exit /b 1
if not exist "zhapp.exe" (
  echo [make_FM] harness reported success but zhapp.exe is missing.
  exit /b 1
)
copy /y zhapp.exe zhapp_fm.exe >nul
if errorlevel 1 exit /b 1
echo [make_FM] flag build saved as zhapp_fm.exe - rebuilding the base binary.

rem Base rebuild, leaving the tree in the normal base state.
python scripts\bump_build.py
if errorlevel 1 exit /b 1
set "ZHAPP_FILE_MANAGER="
python ..\b.py %CLEAN%%FWD% %WANTGO%
exit /b %ERRORLEVEL%
