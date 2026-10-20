@echo off
setlocal
rem Project-local WDK build entry point. This follows the working copyUndo
rem pattern: initialize the WDK environment, restore this project directory,
rem and pass all build arguments through to the CWD-aware Python harness.

if defined WDK_ROOT goto have_wdk_root
set "WDK_ROOT=C:\WinDDK7600.16385.1"

:have_wdk_root
call %WDK_ROOT%\bin\setenv.bat %WDK_ROOT% fre x64 WIN7 no_oacr
if errorlevel 1 exit /b 1

rem setenv.bat changes the current directory, so restore this project folder.
cd /d "%~dp0"
python scripts\generate_icon.py
if errorlevel 1 exit /b 1
python b.py %*
exit /b %ERRORLEVEL%
