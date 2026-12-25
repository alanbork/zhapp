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

test('native file dialogs use the existing synchronous UI-thread bridge', () => {
  assert.match(source, /WM_ZHAPP_NATIVE_DIALOG = WM_APP \+ 3;/);
  assert.match(source, /SetNativeDialogCallback\(show_native_dialog, &app\)/);
  assert.match(source, /SendMessageW\(app->window, WM_ZHAPP_NATIVE_DIALOG/);
  assert.match(source, /GetOpenFileNameW\(&dialog\)/);
  assert.match(source, /GetSaveFileNameW\(&dialog\)/);
  assert.match(source, /SHBrowseForFolderW\(&browse\)/);
});

test('native file dialogs accept bounded NUL-separated filters and keep All files as fallback', () => {
  assert.match(source, /filterUtf8Length/);
  assert.match(source, /utf8_filter_to_wide/);
  assert.match(source, /L"All files \(\*\.\*\)\\0\*\.\*\\0\\0"/);
  assert.match(source, /dialog\.nFilterIndex = 1/);
});

test('allow launch option states the complete capability policy', () => {
  assert.match(source, /L"--allow"/);
  assert.match(source, /--allow SPEC/);
  assert.match(source, /parse_allow_spec/);
  assert.match(source, /options->hasAllowSpec = true/);
  assert.match(source, /app->options\.hasAllowSpec/);
  assert.match(source, /SetAllowedAccess\(app\.options\.allowAccess\)/);
  assert.doesNotMatch(source, /--fs-gateway/);
  assert.doesNotMatch(source, /--auto-approve/);
  assert.doesNotMatch(source, /--allow-read/);
  assert.doesNotMatch(source, /--allow-write/);
  assert.doesNotMatch(source, /--allow-exec/);
});

test('file-manager builds approve named capabilities without prompting', () => {
  assert.match(source, /PermissionExec/);
  assert.match(source, /ID_PERMISSION_EXEC/);
  assert.match(source, /L"Run programs"/);
  assert.match(source, /"exec"/);
  assert.match(source, /"all_drives"/);
  const header = fs.readFileSync(`${__dirname}/../fs_gateway.h`, 'utf8');
  assert.match(header, /PermissionExec = 4/);
  assert.match(header, /PermissionAllDrives = 3/);
});

test('native dialog routes stay inside the authenticated filesystem gateway', () => {
  const gateway = fs.readFileSync(`${__dirname}/../fs_gateway.cpp`, 'utf8');
  assert.match(gateway, /\/__zhapp\/fs\/v1\/open/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/save/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/folder/);
  assert.match(gateway, /dialog_cancelled/);
  assert.match(gateway, /NativeDialogCallback/);
  assert.doesNotMatch(gateway, /IFileOpenDialog|CoCreateInstance/);
});
