'use strict';

// Run with: node --test tests/fs_shell.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');

const shell = fs.readFileSync(`${__dirname}/../fs_shell.cpp`, 'utf8');
const header = fs.readFileSync(`${__dirname}/../fs_shell.h`, 'utf8');
const gateway = fs.readFileSync(`${__dirname}/../fs_gateway.cpp`, 'utf8');

test('shell work runs on one STA thread with a message pump', () => {
  assert.match(header, /ZhappShellInvoke/);
  assert.match(header, /ZhappShellOwnerWindow/);
  assert.match(shell, /CoInitializeEx\(0, COINIT_APARTMENTTHREADED/);
  assert.match(shell, /MsgWaitForMultipleObjects/);
  assert.match(shell, /DispatchMessageW/);
  assert.match(shell, /TablessMain/);
});

test('COM stays out of the gateway request path', () => {
  assert.doesNotMatch(gateway, /CoCreateInstance|IFileOpenDialog|CoInitializeEx/);
});

test('bin recycle, list, restore and empty live in the shell file', () => {
  assert.match(shell, /CLSID_FileOperation/);
  assert.match(shell, /IFileOperationProgressSink/);
  assert.match(shell, /FOLDERID_RecycleBinFolder/);
  assert.match(shell, /SHEmptyRecycleBinW/);
  assert.match(shell, /"undelete"/);
  assert.match(shell, /CMIC_MASK_FLAG_NO_UI/);
  assert.match(shell, /ZhappShellRecycle/);
  assert.match(shell, /ZhappShellListBin/);
  assert.match(shell, /ZhappShellRestore/);
  assert.match(shell, /ZhappShellEmptyBin/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/bin/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/restore/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/empty-bin/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/delete/);
});

test('shell launch, verbs and reveal live in the shell file', () => {
  assert.match(shell, /ShellExecuteExW/);
  assert.match(shell, /ZhappShellExecute/);
  assert.match(shell, /ZhappShellReveal/);
  assert.match(shell, /ZhappShellVerbs/);
  assert.match(shell, /GetCommandString/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/shell-open/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/reveal/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/verbs/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/shell-exec/);
  assert.match(gateway, /\/__zhapp\/fs\/v1\/process/);
  assert.match(gateway, /CreateProcessW/);
});
