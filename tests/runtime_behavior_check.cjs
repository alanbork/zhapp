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
  let reject;
  const promise = new Promise((complete, fail) => { resolve = complete; reject = fail; });
  return { promise, resolve, reject };
}

function makeElement(tagName) {
  const listeners = {};
  const element = {
    tagName: tagName.toUpperCase(),
    id: '',
    children: [],
    parentNode: null,
    attributes: {},
    style: {},
    hidden: false,
    textContent: '',
    value: '',
    addEventListener(name, callback) {
      if (!listeners[name]) listeners[name] = [];
      listeners[name].push(callback);
    },
    dispatchEvent(event) {
      for (const callback of listeners[event.type] || []) callback(event);
      return !event.defaultPrevented;
    },
    appendChild(child) {
      child.parentNode = this;
      this.children.push(child);
      return child;
    },
    insertBefore(child, before) {
      child.parentNode = this;
      const index = this.children.indexOf(before);
      this.children.splice(index < 0 ? this.children.length : index, 0, child);
      return child;
    },
    removeChild(child) {
      const index = this.children.indexOf(child);
      if (index >= 0) this.children.splice(index, 1);
      child.parentNode = null;
      return child;
    },
    remove() {
      if (this.parentNode) this.parentNode.removeChild(this);
    },
    setAttribute(name, value) {
      this.attributes[name] = String(value);
      if (name === 'id') this.id = String(value);
    },
    getAttribute(name) { return this.attributes[name] || null; },
    focus() {},
    select() {},
    click() { this.dispatchEvent({ type: 'click', target: this, defaultPrevented: false }); },
  };
  return element;
}

function makeRuntime(hash, fetchImpl) {
  const timers = [];
  let visibilityHandler;
  const windowListeners = {};
  const clipboard = [];
  const body = makeElement('body');
  const documentListeners = {};
  const walk = (node, callback) => {
    callback(node);
    for (const child of node.children) walk(child, callback);
  };
  const document = {
    visibilityState: 'visible',
    addEventListener(name, callback) {
      if (name === 'visibilitychange') visibilityHandler = callback;
      if (!documentListeners[name]) documentListeners[name] = [];
      documentListeners[name].push(callback);
    },
    body,
    head: makeElement('head'),
    documentElement: makeElement('html'),
    createElement: tagName => makeElement(tagName),
    createTextNode: text => {
      const node = makeElement('#text');
      node.textContent = String(text);
      return node;
    },
    getElementById: id => {
      let match = null;
      walk(body, node => { if (!match && node.id === id) match = node; });
      return match;
    },
    execCommand: () => true,
    dispatchEvent(event) {
      for (const callback of documentListeners[event.type] || []) callback(event);
      return !event.defaultPrevented;
    },
    querySelectorAll: selector => {
      const matches = [];
      walk(body, node => {
        if (selector === 'button' && node.tagName === 'BUTTON') matches.push(node);
        if (selector === 'textarea' && node.tagName === 'TEXTAREA') matches.push(node);
        if (selector === 'input' && node.tagName === 'INPUT') matches.push(node);
      });
      return matches;
    },
  };
  const CustomEvent = function (type, init = {}) {
    this.type = type;
    this.detail = init.detail;
    this.cancelable = !!init.cancelable;
    this.defaultPrevented = false;
    this.preventDefault = () => {
      if (this.cancelable) this.defaultPrevented = true;
    };
  };
  const window = {
    location: { hash },
    document,
    Promise,
    Date,
    URLSearchParams,
    AbortController,
    fetch: fetchImpl,
    CustomEvent,
    navigator: { clipboard: { writeText: async value => clipboard.push(value) } },
    addEventListener(name, callback) {
      if (!windowListeners[name]) windowListeners[name] = [];
      windowListeners[name].push(callback);
    },
    dispatchEvent(event) {
      for (const callback of windowListeners[event.type] || []) callback(event);
      return !event.defaultPrevented;
    },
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
    window,
    document,
    clipboard,
    setVisible(value) {
      document.visibilityState = value ? 'visible' : 'hidden';
      if (visibilityHandler) visibilityHandler();
    },
  };
}

function flush() {
  return new Promise(resolve => setImmediate(resolve));
}

function fireTimer(timers, predicate) {
  const timer = timers.find(candidate => candidate.active && predicate(candidate));
  assert.ok(timer, 'expected an active matching timer');
  timer.active = false;
  timer.callback();
  return timer;
}

function allElements(root) {
  const result = [];
  const visit = node => {
    result.push(node);
    for (const child of node.children) visit(child);
  };
  visit(root);
  return result;
}

function elementText(element) {
  return `${element.value || ''} ${element.textContent || ''} ${element.children.map(elementText).join(' ')}`;
}

function recoveryControls(document) {
  const elements = allElements(document.body);
  const buttons = elements.filter(element => element.tagName === 'BUTTON');
  const copy = buttons.find(button => /copy/i.test(elementText(button)));
  const command = elements.find(element => /--resume-token/.test(elementText(element)));
  return { elements, copy, command };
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

test('disconnect is cancelable so a page can suppress default recovery UI', async () => {
  const pending = deferred();
  const monitor = makeRuntime('#zhapp_token=token-123', () => pending.promise);
  const disconnects = [];
  monitor.window.addEventListener('zhapp:disconnect', event => disconnects.push(event));
  monitor.runtime.on('zhapp:disconnect', detail => detail.preventDefault());
  pending.reject(new Error('server stopped'));
  await flush();
  await flush();
  assert.equal(disconnects.length, 1);
  assert.equal(disconnects[0].cancelable, true);
  assert.match(disconnects[0].detail.error.message, /server stopped/);
  assert.equal(monitor.document.body.children.length, 0);
  assert.equal(monitor.timers.some(timer => timer.active && timer.delay >= 450 && timer.delay <= 550), false);
});

test('uncanceled disconnect creates a copyable restart UI after about 500ms and recovery resets it', async () => {
  let connected = false;
  const calls = [];
  const fetchImpl = (url) => {
    calls.push(url);
    if (url === '/__zhapp/restart-command') {
      return Promise.resolve({ ok: true, status: 200, text: async () => 'zhapp.exe --resume-token' });
    }
    return connected
      ? Promise.resolve({ ok: true, status: 204 })
      : Promise.reject(new Error('server stopped'));
  };
  const monitor = makeRuntime('#zhapp_token=token-123', fetchImpl);
  const disconnects = [];
  monitor.window.addEventListener('zhapp:disconnect', event => disconnects.push(event));
  await flush();
  await flush();
  assert.equal(disconnects.length, 1);
  const recoveryTimer = fireTimer(monitor.timers, timer => timer.delay >= 450 && timer.delay <= 550);
  assert.ok(Math.abs(recoveryTimer.delay - 500) <= 50);
  await flush();

  let controls = recoveryControls(monitor.document);
  assert.ok(controls.elements.length > 1, 'recovery UI should be attached to the document');
  assert.ok(controls.copy, 'recovery UI should include a copy button');
  assert.ok(controls.command, 'recovery UI should include the restart command');
  assert.match(elementText(controls.command), /zhapp\.exe --resume-token token-123/);
  controls.copy.click();
  await flush();
  assert.deepEqual(monitor.clipboard, ['zhapp.exe --resume-token token-123']);

  connected = true;
  await monitor.runtime.ping();
  await flush();
  controls = recoveryControls(monitor.document);
  assert.equal(controls.copy, undefined, 'successful recovery should remove the default UI');
  assert.equal(monitor.timers.some(timer => timer.active && timer.delay >= 450 && timer.delay <= 550), false);

  connected = false;
  await monitor.runtime.ping();
  await flush();
  await flush();
  assert.equal(disconnects.length, 2, 'a later outage should emit a fresh disconnect event');
  assert.ok(monitor.timers.some(timer => timer.active && timer.delay >= 450 && timer.delay <= 550));
  assert.ok(calls.includes('/__zhapp/restart-command'));
});
