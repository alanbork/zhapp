'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const nativeSource = fs.readFileSync(`${__dirname}/../zhapp.cpp`, 'utf8');
const runtimeBlock = nativeSource.match(
  /static const char ZHAPP_RUNTIME_JS\[\] =\n([\s\S]*?)\n\nenum ShutdownReason/
);
assert.ok(runtimeBlock, 'embedded runtime declaration was not found');
const runtimeSource = [...runtimeBlock[1].matchAll(/"((?:\\.|[^"\\])*)"/g)]
  .map(match => JSON.parse(`"${match[1]}"`)).join('');

function deferred() {
  let resolve;
  const promise = new Promise(value => { resolve = value; });
  return { promise, resolve };
}

function makeRuntime(hash, fetchImpl) {
  const timers = [];
  let visibilityHandler;
  const document = {
    visibilityState: 'visible',
    addEventListener(name, callback) {
      if (name === 'visibilitychange') visibilityHandler = callback;
    },
  };
  const window = {
    location: { hash },
    document,
    Promise,
    Date,
    URLSearchParams,
    AbortController,
    fetch: fetchImpl,
    CustomEvent: null,
    setTimeout(callback, delay) {
      const timer = { callback, delay, active: true };
      timers.push(timer);
      return timer;
    },
    clearTimeout(timer) { if (timer) timer.active = false; },
  };
  window.window = window;
  vm.runInNewContext(runtimeSource, { window }, { filename: 'runtime.js' });
  return {
    runtime: window.zhappRuntime,
    timers,
    setVisible(value) {
      document.visibilityState = value ? 'visible' : 'hidden';
      visibilityHandler();
    },
  };
}

function flush() {
  return new Promise(resolve => setImmediate(resolve));
}

test('embedded runtime derives defaults and bounds request duration independently', async () => {
  const calls = [];
  const pending = deferred();
  const runtime = makeRuntime('#', (url, options) => {
    calls.push({ url, options });
    return pending.promise;
  });
  const state = runtime.runtime.getState();
  assert.equal(state.idleTimeoutSeconds, 3600);
  assert.equal(state.pingIntervalSeconds, 1800);
  assert.equal(state.requestTimeoutSeconds, 10);
  assert.equal(state.successes, 0);
  assert.equal(calls[0].url, '/__zhapp/ping');
  assert.equal(calls[0].options.credentials, 'omit');
  assert.ok(runtime.timers.some(timer => timer.active && timer.delay === 10000));
  pending.resolve({ ok: true, status: 200 });
  await flush();
  assert.equal(runtime.runtime.getState().successes, 1);
  assert.ok(runtime.timers.some(timer => timer.active && timer.delay === 1800000));
});

test('embedded runtime prevents overlapping pings and recovers after visibility', async () => {
  const first = deferred();
  const second = deferred();
  const calls = [];
  const monitor = makeRuntime('#zhapp_idle_timeout=60&zhapp_ping_interval=20', () => {
    calls.push(calls.length);
    return (calls.length === 1 ? first : second).promise;
  });
  assert.equal(calls.length, 1);
  const duplicate = monitor.runtime.ping();
  assert.equal(calls.length, 1);
  monitor.setVisible(true);
  first.resolve({ ok: true, status: 200 });
  await flush();
  assert.equal(calls.length, 2);
  second.resolve({ ok: true, status: 200 });
  await duplicate;
  await flush();
  assert.equal(monitor.runtime.getState().successes, 2);
});
