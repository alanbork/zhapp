'use strict';

// Run with: node --test tests/api_demo.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(`${__dirname}/../examples/api-demo.html`, 'utf8');
const permissions = fs.readFileSync(`${__dirname}/../examples/api-demo.permissions`, 'utf8');
const scripts = [...html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script\s*>/gi)];
assert.equal(scripts.length, 2, 'the API demo must contain the runtime and adapter scripts');
assert.match(scripts[0][1], /\bsrc=["']\/__zhapp\/runtime\.js["']/i);
assert.doesNotMatch(scripts[1][1], /\bsrc\s*=/i);
const context = vm.createContext({
  TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, URLSearchParams, AbortController, console,
  btoa: value => Buffer.from(value, 'binary').toString('base64'),
});
vm.runInContext(scripts[1][2], context, { filename: 'api-demo.html', timeout: 2000 });
const api = context.ZhappApiDemo;
assert.ok(api, 'the inline script must export globalThis.ZhappApiDemo without a document');

function listing(records) {
  return records.map(JSON.stringify).join('\n') + '\n' + JSON.stringify({ type: 'end', count: records.length }) + '\n';
}

function response({ text = '', bytes = [], status = 200, headers = {} } = {}) {
  return {
    ok: status >= 200 && status < 300,
    status,
    headers: { get: name => headers[name] ?? headers[name.toLowerCase()] ?? null },
    text: async () => text,
    json: async () => JSON.parse(text),
    arrayBuffer: async () => Uint8Array.from(bytes).buffer,
  };
}

test('extracts only hash token metadata and advertises the eventual restart endpoint', () => {
  assert.equal(api.tokenFromHash('#zhapp_token=secret%20value&zhapp_idle_timeout=45'), 'secret value');
  assert.equal(api.tokenFromHash('?zhapp_token=wrong'), '');
  assert.equal(api.idleTimeoutSeconds('#zhapp_idle_seconds=20'), 20);
  assert.equal(api.idleTimeoutSeconds('#zhapp_idle_timeout=0'), 3600);
  assert.equal(api.RESTART_PATH, '/__zhapp/restart-command');
  assert.equal(api.PING_PATH, '/__zhapp/ping');
});

test('runtime adapter forwards lifecycle events and completes a token-free restart command', async () => {
  const listeners = {};
  const starts = [];
  const runtime = {
    on(name, callback) { listeners[name] = callback; return () => { delete listeners[name]; }; },
    ping() { return Promise.resolve({ ok: true, status: 204 }); },
    start() { starts.push('start'); return Promise.resolve(); },
    getState() { return { idleTimeoutSeconds: 120, pingIntervalSeconds: 60 }; },
    getRestartCommand() { return Promise.resolve('server.exe --resume-token'); },
  };
  const results = [];
  const restarts = [];
  const adapter = api.createRuntimeAdapter(runtime, 'token-123', {
    onSuccess: detail => results.push(['success', detail.status]),
    onFailure: error => results.push(['failure', error.message]),
    onRestart: command => restarts.push(command),
  });
  adapter.start();
  listeners['zhapp:ping-success']({ status: 200 });
  listeners['zhapp:ping-failure']({ error: new Error('connection refused') });
  listeners['zhapp:restart-command']({ command: 'server.exe --resume-token' });
  assert.deepEqual(results, [['success', 200], ['failure', 'connection refused']]);
  assert.deepEqual(restarts, ['server.exe --resume-token token-123']);
  assert.deepEqual(await adapter.getRestartCommand(), 'server.exe --resume-token token-123');
  assert.deepEqual(starts, ['start']);
  adapter.dispose();
  assert.equal(Object.keys(listeners).length, 0);
});

test('restart command lookup uses the known token only after receiving a token-free template', () => {
  assert.equal(api.completeRestartCommand(
    '"C:\\Program Files\\zhapp.exe" "C:\\demo.zhapp" --port 43127 --no-browser --resume-token\n',
    'token-123'),
  '"C:\\Program Files\\zhapp.exe" "C:\\demo.zhapp" --port 43127 --no-browser --resume-token token-123');
  assert.throws(() => api.completeRestartCommand('already contains token-123 --resume-token', 'token-123'), /invalid restart command/i);
  assert.equal(api.hasRestartCommand('server.exe --resume-token token-123'), true);
  assert.equal(api.hasRestartCommand('No restart command was cached.'), false);
});

test('gateway covers list, read, write, mkdir, move, copy and recycle with authenticated same-origin requests', async () => {
  const calls = [];
  const records = [{ path: 'C:\\demo\\notes.txt', name: 'notes.txt', kind: 'file', size: 3 }];
  const gateway = api.createGateway('test-token', async (...args) => {
    calls.push(args);
    const [url] = args;
    if (url.endsWith('/list')) return response({ text: listing(records) });
    if (url.endsWith('/read')) return response({ bytes: [97, 98, 99], headers: { 'X-Zhapp-Size': '3' } });
    if (url.endsWith('/write')) return response({ text: JSON.stringify({ bytesWritten: 3, size: 3, mtimeUnixMs: 1 }) });
    return response({ text: JSON.stringify({ operation: url.split('/').pop() }) });
  });
  const signal = new AbortController().signal;
  assert.deepEqual(JSON.parse(JSON.stringify(await gateway.list('C:/demo', { signal }))), records);
  assert.equal((await gateway.read('C:/demo/notes.txt', { signal })).size, 3);
  await gateway.write('C:/demo/notes.txt', Uint8Array.of(97, 98, 99), { signal });
  await gateway.mkdir('C:/demo/new', { signal });
  await gateway.move('C:/demo/notes.txt', 'C:/demo/moved.txt', { signal });
  await gateway.copy('C:/demo/moved.txt', 'C:/backup/moved.txt', { signal });
  await gateway.recycle('C:/demo/moved.txt', { signal });
  assert.deepEqual(calls.map(([url]) => url), [
    '/__zhapp/fs/v1/list', '/__zhapp/fs/v1/read', '/__zhapp/fs/v1/write', '/__zhapp/fs/v1/mkdir',
    '/__zhapp/fs/v1/move', '/__zhapp/fs/v1/copy', '/__zhapp/fs/v1/recycle',
  ]);
  for (const [, options] of calls) {
    assert.equal(options.mode, 'same-origin');
    assert.equal(options.headers.Authorization, 'Bearer test-token');
    assert.equal(options.signal, signal);
  }
  assert.deepEqual(JSON.parse(calls[3][1].body), { path: 'C:\\demo\\new' });
  assert.deepEqual(JSON.parse(calls[4][1].body), { source: 'C:\\demo\\notes.txt', destination: 'C:\\demo\\moved.txt', overwrite: false });
  assert.equal(JSON.parse(calls[5][1].body).destination, 'C:\\backup\\moved.txt');
  assert.deepEqual(JSON.parse(calls[6][1].body), { source: 'C:\\demo\\moved.txt' });
  assert.match(calls[2][1].headers['X-Zhapp-Path'], /^[A-Za-z0-9_-]+$/);
  assert.equal(Buffer.from(calls[2][1].headers['X-Zhapp-Path'], 'base64url').toString(), 'C:\\demo\\notes.txt');
});

test('invalid paths and missing tokens fail before gateway fetch', async () => {
  let calls = 0;
  const fetcher = async () => { calls++; return response({ text: listing([]) }); };
  for (const path of ['', 'relative.txt', 'C:relative', '/rooted', 'C:/bad\0name']) await assert.rejects(() => api.createGateway('token', fetcher).list(path));
  await assert.rejects(() => api.createGateway('', fetcher).read('C:/demo/a.txt'), /token|launch/i);
  assert.equal(calls, 0);
});

test('markup uses the built-in runtime and includes a copyable restart failure state without permanent delete', () => {
  assert.match(html, /Content-Security-Policy/);
  assert.match(html, /script-src 'self' 'unsafe-inline'/);
  assert.match(html, /connect-src 'self'/);
  assert.match(html, /<script\s+src=["']\/__zhapp\/runtime\.js["']\s*><\/script>/i);
  assert.match(html, /id="restart-command"[^>]*readonly/);
  assert.match(html, /Win<\/kbd>\+<kbd>R/);
  assert.match(html, /\/__zhapp\/restart-command/);
  assert.match(html, /\/__zhapp\/fs\/v1\//);
  assert.doesNotMatch(html, /\/__zhapp\/fs\/v1\/delete/);
  assert.doesNotMatch(scripts[1][2], /setInterval|fetchImpl\(PING_PATH|restartRequestOptions/);
  assert.doesNotMatch(html, /\.innerHTML\s*=|\.insertAdjacentHTML\s*\(/);
});

test('API demo declares startup filesystem permissions beside the entrypoint', () => {
  assert.match(permissions, /(^|\n)read=true\s*(\n|$)/);
  assert.match(permissions, /(^|\n)write=true\s*(\n|$)/);
  assert.match(permissions, /(^|\n)scope=all_fixed_local_drives\s*(\n|$)/);
});

test('DOM adapter updates the existing keep-alive and restart controls from runtime events', async () => {
  const ids = [
    'output', 'token-status', 'ping-status', 'failure', 'failure-message', 'restart-command',
    'copy-restart', 'copy-status', 'ping', 'list-form', 'read-form', 'write-form',
    'mkdir-form', 'move-copy-form', 'recycle-form', 'list-directory', 'read-path',
    'write-path', 'write-text', 'mkdir-path', 'source-path', 'destination-path', 'recycle-path',
  ];
  const elements = new Map();
  for (const id of ids) elements.set(id, {
    id, value: id === 'restart-command' ? 'The restart command is cached while the server is running.' : '',
    textContent: '', className: '', hidden: id !== 'failure', disabled: false,
    addEventListener(name, callback) { this['on' + name] = callback; },
    querySelectorAll: () => [],
    focus() {}, select() {},
  });
  const forms = ids.filter(id => /-form$/.test(id)).map(id => elements.get(id));
  for (const form of forms) form.querySelectorAll = () => [];
  const listeners = {};
  const runtime = {
    metadata: { idleTimeoutSeconds: 120, pingIntervalSeconds: 60, hasToken: true },
    on(name, callback) { listeners[name] = callback; return () => delete listeners[name]; },
    start() { return Promise.resolve({ ok: true, status: 200 }); },
    ping() { return Promise.resolve({ ok: true, status: 204 }); },
    getState() { return { idleTimeoutSeconds: 120, pingIntervalSeconds: 60 }; },
    getRestartCommand() { return Promise.resolve('server.exe --resume-token'); },
  };
  const context = vm.createContext({
    TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, URLSearchParams, AbortController, console,
    btoa: value => Buffer.from(value, 'binary').toString('base64'),
    location: { hash: '#zhapp_token=token-123&zhapp_idle_timeout=120' },
    fetch: async () => response(),
    zhappRuntime: runtime,
    confirm: () => true,
    navigator: { clipboard: { writeText: async () => {} } },
    document: {
      getElementById: id => elements.get(id),
      querySelectorAll: selector => selector === 'form' ? forms : [],
      execCommand: () => true,
    },
  });
  vm.runInContext(scripts[1][2], context, { filename: 'api-demo.html', timeout: 2000 });
  await new Promise(resolve => setImmediate(resolve));
  listeners['zhapp:ping-success']({ status: 200 });
  assert.equal(elements.get('ping-status').textContent, 'Keep-alive OK (200)');
  listeners['zhapp:ping-failure']({ error: new Error('connection refused') });
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(elements.get('failure').hidden, false);
  assert.equal(elements.get('restart-command').value, 'server.exe --resume-token token-123');
  assert.match(elements.get('failure-message').textContent, /connection refused/);
});
