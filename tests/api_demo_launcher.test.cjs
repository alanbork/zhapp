'use strict';

// Run with: node --test tests/api_demo_launcher.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');

const launcher = fs.readFileSync(`${__dirname}/../test-api-demo.bat`, 'utf8');

test('API demo launcher is project-relative and uses the authenticated ready URL', () => {
  assert.match(launcher, /set "PROJECT_DIR=%~dp0"/i);
  assert.match(launcher, /set "READY_FILE=%TEMP%\\zhapp-api-demo-%RANDOM%-%RANDOM%\.ready"/i);
  assert.match(launcher, /start "" \/b "%PROJECT_DIR%zhapp\.exe" "%PROJECT_DIR%examples\\api-demo\.html" --fs-gateway --no-browser --port 0 --ready-file "%READY_FILE%"/i);
  assert.match(launcher, /if exist "%READY_FILE%" goto ready/i);
  assert.match(launcher, /for \/f "usebackq delims=" %%U in \("%READY_FILE%"\)/i);
  assert.match(launcher, /start "" "!launchUrl!"/i);
  assert.match(launcher, /goto wait_ready/i);
  assert.match(launcher, /if not exist "%READY_FILE%" goto finished/i);
  assert.match(launcher, /goto wait_exit/i);
  assert.match(launcher, /set "FIXTURE_DIR=%TEMP%\\zhapp-api-demo-files-%RANDOM%-%RANDOM%"/i);
  assert.match(launcher, /md "%FIXTURE_DIR%"/i);
  assert.match(launcher, /read-me\.txt/i);
  assert.match(launcher, /write-me\.txt/i);
  assert.match(launcher, /rmdir \/s \/q "%FIXTURE_DIR%"/i);
  assert.doesNotMatch(launcher, /--resume-token\s+\S+|zhapp_token\s*[=:#]|Authorization:\s*Bearer\s+\S+/i);
  assert.doesNotMatch(launcher, /(?:^|["'= ])(?:[A-Z]:\\|\\\\[^%])/im);
});

test('API demo launcher documents the manual permission trigger', () => {
  assert.match(launcher, /absolute Windows path/i);
  assert.match(launcher, /approval\/permission dialog/i);
  assert.match(launcher, /confirmed mutation/i);
  assert.match(launcher, /gateway endpoints/i);
});
