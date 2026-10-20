@echo off
rem Both offline suites for a built Windows binary; equivalent to npm test.
rem Set PYTHON or ZHAPP_TEST_PYTHON when the interpreter is not on PATH.
node "%~dp0scripts\test.cjs"
exit /b %ERRORLEVEL%
