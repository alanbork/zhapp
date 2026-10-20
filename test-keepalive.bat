@echo off
setlocal EnableExtensions EnableDelayedExpansion
rem Real-world keep-alive test: leave the browser tab open for the rest of the day.
rem The monitor records each attempt in the page instead of relying on an alert.
set "IDLE_SECONDS=3600"
set "EXPECTED_PING_SECONDS=1200"
set "READY_FILE=%TEMP%\zhapp-keepalive-%RANDOM%-%RANDOM%.ready"
if not exist "%~dp0zhapp.exe" (
  echo zhapp.exe is missing. Build first with: build.bat -cZ
  exit /b 1
)
echo Starting zhapp with a %IDLE_SECONDS%-second idle timeout...
echo Expected browser cadence: one /__zhapp/ping attempt every %EXPECTED_PING_SECONDS% seconds.
echo Inspect the monitor event log: each START row is an actual attempt, and each
echo OK or FAIL row includes the response time or the precise failure reason.
echo Leave the keep-alive monitor tab open. Close the native app to finish.

rem Start without the built-in browser launch so this script can add the
rem realistic 30-minute cadence to the monitor's URL fragment.
start "" /b "%~dp0zhapp.exe" "%~dp0tests\keepalive-monitor.html" --no-browser --ready-file "%READY_FILE%" --idle-timeout %IDLE_SECONDS%
set /a waitSeconds=0
:wait_ready
if exist "%READY_FILE%" goto ready
set /a waitSeconds+=1
if !waitSeconds! geq 30 (
  echo zhapp did not create its ready file within 30 seconds.
  del /q "%READY_FILE%" >nul 2>&1
  exit /b 1
)
>nul timeout /t 1 /nobreak
goto wait_ready

:ready
set "launchUrl="
for /f "usebackq delims=" %%U in ("%READY_FILE%") do if not defined launchUrl set "launchUrl=%%U"
if not defined launchUrl (
  echo zhapp created an empty ready file.
  del /q "%READY_FILE%" >nul 2>&1
  exit /b 1
)
start "" "!launchUrl!&zhapp_ping_interval=%EXPECTED_PING_SECONDS%"

rem The native app removes the ready file while shutting down. Keep this
rem console alive so a double-clicked test has a clear lifetime.
:wait_exit
if not exist "%READY_FILE%" goto finished
>nul timeout /t 1 /nobreak
goto wait_exit

:finished
del /q "%READY_FILE%" >nul 2>&1
set "status=0"
echo zhapp keep-alive test ended with exit code %status%.
exit /b %status%
