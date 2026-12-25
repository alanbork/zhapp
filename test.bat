@echo off
rem Offline JavaScript and native-Windows suites for a built binary.
rem Set PYTHON or ZHAPP_TEST_PYTHON when the interpreter is not on PATH.
rem Live console plus a transcript log: streams stay separate so test
rem colors pass through. Full text lands in last-test.log.
set "ZHAPP_LOG=%~dp0last-test.log"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0scripts\run-with-transcript.ps1" -LogPath "%ZHAPP_LOG%"
set "RC=%ERRORLEVEL%"
if %RC% neq 0 (
  echo [test] FAILED ^(rc=%RC%^) - full log: "%ZHAPP_LOG%" 1>&2
  findstr /C:"FAIL step=" "%ZHAPP_LOG%" 1>&2
  exit /b %RC%
)
echo [test] PASSED - full log: "%ZHAPP_LOG%"
exit /b %RC%
