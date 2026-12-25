'use strict';

// The JavaScript checks and the portable Python server use only standard
// libraries. The portable implementation and its isolated test live under
// cross-platform/; the Windows executable suite remains available here.
const fs = require('node:fs');
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const root = path.resolve(__dirname, '..');

function run(command, args, options = {}) {
  const result = spawnSync(command, args, {
    cwd: root,
    stdio: 'inherit',
    timeout: 180000,
    ...options,
  });
  if (result.error) throw new Error(`${command}: ${result.error.message}`);
  if (result.status !== 0) {
    throw new Error(`${command} failed (${result.signal || result.status})`);
  }
  return result.stdout;
}

try {
  const expected = fs.readFileSync(path.join(root, 'cross-platform', '.nvmrc'), 'utf8').trim();
  const expectedMajor = expected.split('.')[0];
  const actualMajor = process.versions.node.split('.')[0];
  if (actualMajor !== expectedMajor) {
    throw new Error(`Node ${expectedMajor}.x is required; found ${process.versions.node}`);
  }
  run(process.execPath, ['--test', 'tests/file_browser.test.cjs']);
  run(process.execPath, ['--test', 'tests/photo_organizer.test.cjs']);
  run(process.execPath, ['--test', 'tests/keepalive_monitor.test.cjs']);
  run(process.execPath, ['--test', 'tests/runtime_behavior_check.cjs']);
  run(process.execPath, ['--test', 'tests/api_demo.test.cjs']);
  run(process.execPath, ['--test', 'tests/api_demo_launcher.test.cjs']);
  run(process.execPath, ['--test', 'tests/launcher_config.test.cjs']);
  run(process.execPath, ['--test', 'tests/permission_dialog.test.cjs']);
  run(process.execPath, ['--test', 'tests/fs_shell.test.cjs']);
  run(process.execPath, ['--test', 'tests/tray_activation.test.cjs']);
  run(process.execPath, ['--test', 'tests/app_resources.test.cjs']);

  if (process.platform === 'win32') {
    const executable = path.join(root, 'zhapp.exe');
    if (!fs.existsSync(executable)) {
      throw new Error('zhapp.exe is missing. Build with WDK before running the Windows suite.');
    }
    const tests = path.join(root, 'tests', 'run_tests.py');
    const python = process.env.ZHAPP_TEST_PYTHON || process.env.PYTHON || 'python';
    run(python, [tests, '--exe', executable]);
    const flagExecutable = process.env.ZHAPP_FILE_MANAGER_EXE;
    if (flagExecutable) {
      if (!fs.existsSync(flagExecutable)) {
        throw new Error(`ZHAPP_FILE_MANAGER_EXE is set but missing: ${flagExecutable}`);
      }
      run(python, [tests, '--exe', flagExecutable, '--file-manager']);
    } else {
      console.log('zhapp checks: flag-build suite skipped (set ZHAPP_FILE_MANAGER_EXE to a ZHAPP_FILE_MANAGER=1 build to enable).');
    }
  } else if (process.platform === 'linux') {
    const python = process.env.ZHAPP_PORTABLE_PYTHON || 'python3';
    run(python, ['cross-platform/tests/portable_server_test.py']);
  } else {
    throw new Error(`Unsupported platform: ${process.platform}. Use Windows or the Linux Docker image.`);
  }
} catch (error) {
  console.error(`zhapp checks FAILED: ${error.message}`);
  process.exitCode = 1;
}
