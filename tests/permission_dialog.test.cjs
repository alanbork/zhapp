'use strict';

// Run with: node --test tests/permission_dialog.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');

const source = fs.readFileSync(`${__dirname}/../zhapp.cpp`, 'utf8');

test('permission prompts are marshaled to the tray UI thread', () => {
  assert.match(source, /static const UINT WM_ZHAPP_PERMISSION = WM_APP \+ 2;/);
  assert.match(source, /SendMessageW\(app->window, WM_ZHAPP_PERMISSION, 0, \(LPARAM\)&prompt\)/);
  assert.match(source, /case WM_ZHAPP_PERMISSION:/);
  assert.match(source, /DialogBoxIndirectParamW\(prompt->app->instance/);
});

test('permission prompt gives a visible foreground fallback', () => {
  assert.match(source, /SetWindowPos\(window, HWND_TOP/);
  assert.match(source, /SetForegroundWindow\(window\)/);
  assert.match(source, /FlashWindowEx\(&flash\)/);
});

test('folder grant storage remains alive through gateway validation', () => {
  assert.match(source, /prompt->dialog\.folderUtf8\.c_str\(\)/);
  assert.match(source, /return prompt\.result;/);
});

test('entrypoint permission manifests are loaded before browser launch', () => {
  assert.match(source, /ReadEntrypointPermissionManifest/);
  assert.match(source, /\.permissions/);
  assert.match(source, /parse_permission_manifest/);
  assert.match(source, /RequestPermission\(folderUtf8/);
  assert.match(source, /open_browser\(&app\)/);
  assert.ok(source.indexOf('RequestPermission(folderUtf8') < source.indexOf('open_browser(&app)'));
});

test('request-time fallback attempts input-queue attachment', () => {
  assert.match(source, /AttachThreadInput\(currentThread, foregroundThread, TRUE\)/);
  assert.match(source, /AttachThreadInput\(currentThread, foregroundThread, FALSE\)/);
});
