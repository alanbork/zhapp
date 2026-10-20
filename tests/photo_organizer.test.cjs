'use strict';

// Run with: node --test tests/photo_organizer.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(`${__dirname}/../examples/photo-organizer.html`, 'utf8');
const scripts = [...html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script\s*>/gi)];
assert.equal(scripts.length, 1, 'the photo organizer must contain one inline script');
const context = vm.createContext({
  TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, URL, URLSearchParams,
  Headers, AbortController, Blob, console, btoa,
});
vm.runInContext(scripts[0][2], context, { filename: 'photo-organizer.html', timeout: 2000 });
const api = context.PhotoOrganizer;
assert.ok(api, 'the inline script must export globalThis.PhotoOrganizer without a document');

const listing = records => records.map(JSON.stringify).join('\n') +
  '\n' + JSON.stringify({ type: 'end', count: records.length }) + '\n';
const response = ({ text = '', bytes = [], status = 200, headers = {} } = {}) => ({
  ok: status >= 200 && status < 300,
  status,
  headers: { get: name => headers[name] ?? headers[name.toLowerCase()] ?? null },
  text: async () => text,
  json: async () => JSON.parse(text),
  arrayBuffer: async () => Uint8Array.from(bytes).buffer,
});

test('photo organizer exports path and image helpers', () => {
  for (const name of ['normalizeDirectory', 'parentDirectory', 'childPath',
    'parseListing', 'previewKind', 'createGateway', 'positiveSeconds',
    'readyIdleTimeoutSeconds', 'startKeepAlive']) {
    assert.equal(typeof api[name], 'function', name);
  }
  assert.equal(api.normalizeDirectory('C:/photos/../photos/holiday'), 'C:\\photos\\holiday');
  assert.equal(api.childPath('C:/photos', 'snow #1.jpg'), 'C:\\photos\\snow #1.jpg');
  assert.equal(api.previewKind('IMG_001.JPG'), 'image');
  assert.equal(api.previewKind('notes.txt'), 'other');
});

test('photo organizer keep-alive pings its dedicated endpoint at half the timeout', async () => {
  const calls = [];
  let intervalCallback;
  let cleared;
  const stop = api.startKeepAlive(30, async (...args) => {
    calls.push(args);
    return response();
  }, {
    setInterval(callback, delay) { intervalCallback = callback; assert.equal(delay, 15000); return 'timer'; },
    clearInterval(timer) { cleared = timer; },
  });
  intervalCallback();
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(calls.length, 1);
  assert.equal(calls[0][0], '/__zhapp/ping');
  assert.equal(calls[0][1].method, 'GET');
  assert.equal(calls[0][1].cache, 'no-store');
  stop();
  assert.equal(cleared, 'timer');
});

test('photo organizer parses a complete listing and rejects incomplete data', () => {
  const records = [{
    path: 'C:/photos/snow #1.jpg', name: 'snow #1.jpg', kind: 'file', size: 12,
    mtimeUtc: '2026-10-17T12:34:56.000Z', mtimeUnixMs: 1792240496000,
  }, {
    path: 'C:/photos/holiday', name: 'holiday', kind: 'directory', size: 0,
    mtimeUtc: '2026-10-17T12:34:56.000Z', mtimeUnixMs: 1792240496000,
  }];
  assert.deepEqual(JSON.parse(JSON.stringify(api.parseListing(listing(records)))), records);
  assert.throws(() => api.parseListing(JSON.stringify(records[0]) + '\n'), /incomplete|end/i);
});

test('gateway sends authenticated list, read, move, copy and recycle requests', async () => {
  const calls = [];
  const gateway = api.createGateway('photo-capability', async (...args) => {
    calls.push(args);
    const [url] = args;
    if (url.endsWith('/list')) return response({ text: listing([]) });
    if (url.endsWith('/read')) return response({ bytes: [255, 216], headers: { 'X-Zhapp-Size': '2' } });
    return response({ text: JSON.stringify({ operation: url.endsWith('/copy') ? 'copy' : url.endsWith('/move') ? 'move' : 'recycle' }) });
  });
  const signal = new AbortController().signal;
  await gateway.list('C:/photos', { signal });
  await gateway.mkdir('C:/photos/new-album', { signal });
  await gateway.read('C:/photos/snow #1.jpg', { signal });
  await gateway.move('C:/photos/snow #1.jpg', 'C:/photos/renamed.jpg', { signal });
  await gateway.copy('C:/photos/renamed.jpg', 'C:/backup/renamed.jpg', { signal });
  await gateway.recycle('C:/photos/renamed.jpg', { signal });

  assert.deepEqual(calls.map(([url]) => url), [
    '/__zhapp/fs/v1/list', '/__zhapp/fs/v1/mkdir', '/__zhapp/fs/v1/read', '/__zhapp/fs/v1/move',
    '/__zhapp/fs/v1/copy', '/__zhapp/fs/v1/recycle',
  ]);
  for (const [, options] of calls) {
    assert.equal(options.method, 'POST');
    assert.equal(options.mode, 'same-origin');
    assert.equal(options.headers.Authorization, 'Bearer photo-capability');
    assert.equal(options.signal, signal);
  }
  assert.deepEqual(JSON.parse(calls[1][1].body), { path: 'C:\\photos\\new-album' });
  assert.deepEqual(JSON.parse(calls[3][1].body), {
    source: 'C:\\photos\\snow #1.jpg', destination: 'C:\\photos\\renamed.jpg',
  });
  assert.deepEqual(JSON.parse(calls[4][1].body), {
    source: 'C:\\photos\\renamed.jpg', destination: 'C:\\backup\\renamed.jpg',
  });
  assert.deepEqual(JSON.parse(calls[5][1].body), { source: 'C:\\photos\\renamed.jpg' });
});

test('photo organizer markup keeps the gateway scoped and labels literal', () => {
  assert.match(html, /Content-Security-Policy/);
  assert.match(html, /connect-src 'self'/);
  assert.match(html, /img-src blob:/);
  assert.match(html, /\.textContent\b/);
  assert.doesNotMatch(html, /<script\s+src=/i);
  assert.doesNotMatch(html, /\.innerHTML\s*=|\.insertAdjacentHTML\s*\(/);
  assert.match(html, /id="rename"/);
  assert.match(html, /id="move"/);
  assert.match(html, /id="copy"/);
  assert.match(html, /id="recycle"/);
});
