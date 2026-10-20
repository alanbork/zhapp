'use strict';

// Run with: node --test tests/tray_activation.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');

const source = fs.readFileSync(`${__dirname}/../zhapp.cpp`, 'utf8');
const trayHandler = source.match(
  /case WM_ZHAPP_TRAY:\n([\s\S]*?)\n        return 0;/
);
const destroyHandler = source.match(
  /case WM_DESTROY:\n([\s\S]*?)\n        return 0;/
);
const shutdownFunction = source.match(
  /static void shutdown_app\(AppState \*app, ShutdownReason reason\)\n\{([\s\S]*?)\n\}\n\nstatic void post_shutdown/
);
const removeFunction = source.match(
  /static void remove_tray_icon\(AppState \*app\)\n\{([\s\S]*?)\n\}\n\nstatic bool add_tray_icon/
);

assert.ok(trayHandler, 'tray callback handler was not found');
assert.ok(destroyHandler, 'tray window destroy handler was not found');
assert.ok(shutdownFunction, 'shutdown function was not found');
assert.ok(removeFunction, 'tray removal function was not found');

test('single primary activation opens the tray menu, including select notifications', () => {
  assert.match(
    trayHandler[1],
    /else if \(app && \(lParam == WM_LBUTTONUP \|\| lParam == NIN_SELECT\)\)\s+show_tray_menu\(app\);/
  );
});

test('tray context menus and double-click behavior remain available', () => {
  assert.match(
    trayHandler[1],
    /if \(app && \(lParam == WM_RBUTTONUP \|\| lParam == WM_CONTEXTMENU\)\)\s+show_tray_menu\(app\);/
  );
  assert.match(
    trayHandler[1],
    /else if \(app && lParam == WM_LBUTTONDBLCLK\)\s+open_browser\(app\);/
  );
});

test('tray cleanup is idempotent and guarded by object and window lifetimes', () => {
  assert.match(removeFunction[1], /if \(app->trayAdded\)[\s\S]*?NIM_DELETE/);
  assert.match(removeFunction[1], /app->trayAdded = false;/);
  assert.match(shutdownFunction[1], /remove_tray_icon\(app\);[\s\S]*?app->server\.Stop\(\);/);
  assert.match(destroyHandler[1], /remove_tray_icon\(app\);[\s\S]*?app->window = 0;/);
  assert.match(
    source,
    /~AppState\(\)[\s\S]*?remove_tray_icon\(this\);/
  );
});
