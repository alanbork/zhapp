@echo off
setlocal EnableExtensions EnableDelayedExpansion
rem Manual approval/permission UI flow for the real filesystem gateway.
rem The script uses its own directory so it also works from another CWD.
set "PROJECT_DIR=%~dp0"
set "READY_FILE=%TEMP%\zhapp-api-demo-%RANDOM%-%RANDOM%.ready"
set "FIXTURE_DIR=%TEMP%\zhapp-api-demo-files-%RANDOM%-%RANDOM%"

if not exist "%PROJECT_DIR%zhapp.exe" (
  echo zhapp.exe is missing. Build first with: build.bat -cZ
  exit /b 1
)
if not exist "%PROJECT_DIR%examples\api-demo.html" (
  echo examples\api-demo.html is missing from the project directory.
  exit /b 1
)
del /q "%READY_FILE%" >nul 2>&1
if exist "%FIXTURE_DIR%" (
  echo Could not create a unique temporary API demo fixture directory.
  exit /b 1
)
md "%FIXTURE_DIR%"
if errorlevel 1 (
  echo Could not create the temporary API demo fixture directory.
  exit /b 1
)
>"%FIXTURE_DIR%\read-me.txt" echo zhapp API approval test fixture
>"%FIXTURE_DIR%\write-me.txt" echo replace this text after granting modify access
md "%FIXTURE_DIR%\new-folder" >nul 2>&1

echo Starting the API demo with the filesystem gateway enabled...
echo Enter an absolute Windows path, starting with this temporary directory: %FIXTURE_DIR%
echo List it, read read-me.txt, then perform a confirmed mutation on write-me.txt
echo or create new-folder\child to exercise the native approval/permission dialog
echo and gateway endpoints.
echo Close the zhapp tray application when the manual check is complete.

rem Let the native process create the authenticated launch URL, then open that
rem URL from the ready file. This keeps the bearer token out of this script.
start "" /b "%PROJECT_DIR%zhapp.exe" "%PROJECT_DIR%examples\api-demo.html" --fs-gateway --no-browser --port 0 --ready-file "%READY_FILE%"
set /a waitSeconds=0
:wait_ready
if exist "%READY_FILE%" goto ready
set /a waitSeconds+=1
if !waitSeconds! geq 30 (
  echo zhapp did not create its ready file within 30 seconds.
  goto failed
)
>nul timeout /t 1 /nobreak
goto wait_ready

:ready
set "launchUrl="
for /f "usebackq delims=" %%U in ("%READY_FILE%") do if not defined launchUrl set "launchUrl=%%U"
if not defined launchUrl (
  echo zhapp created an empty ready file.
  goto failed
)
start "" "!launchUrl!"

rem zhapp removes the ready file during normal shutdown. Keep this console alive
rem so a double-clicked run has a clear lifetime and status.
:wait_exit
if not exist "%READY_FILE%" goto finished
>nul timeout /t 1 /nobreak
goto wait_exit

:finished
del /q "%READY_FILE%" >nul 2>&1
rmdir /s /q "%FIXTURE_DIR%" >nul 2>&1
echo API demo approval/permission flow ended.
exit /b 0

:failed
del /q "%READY_FILE%" >nul 2>&1
rmdir /s /q "%FIXTURE_DIR%" >nul 2>&1
exit /b 1
