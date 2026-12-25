'use strict';

// Run with: node --test tests/photo_organizer.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(`${__dirname}/../examples/photo-organizer.html`, 'utf8');
const scripts = [...html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script\s*>/gi)];
assert.equal(scripts.length, 2, 'the photo organizer must load the built-in runtime before its inline application script');
assert.match(scripts[0][1], /src=["']\/__zhapp\/runtime\.js["']/i);
assert.doesNotMatch(scripts[1][1], /\bsrc\s*=/i);
const context = vm.createContext({
  TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, URL, URLSearchParams,
  Headers, AbortController, Blob, console, btoa,
});
vm.runInContext(scripts[1][2], context, { filename: 'photo-organizer.html', timeout: 2000 });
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
    'parseListing', 'parseMutation', 'previewKind', 'createGateway']) {
    assert.equal(typeof api[name], 'function', name);
  }
  assert.equal(api.normalizeDirectory('C:/photos/../photos/holiday'), 'C:\\photos\\holiday');
  assert.equal(api.childPath('C:/photos', 'snow #1.jpg'), 'C:\\photos\\snow #1.jpg');
  assert.equal(api.previewKind('IMG_001.JPG'), 'image');
  assert.equal(api.previewKind('notes.txt'), 'other');
});

test('markup delegates keep-alive to the built-in runtime', () => {
  assert.match(html, /script-src 'self' 'unsafe-inline'/);
  assert.doesNotMatch(html, /startKeepAlive|setInterval|\/__zhapp\/ping/);
});

test('photo organizer parses a complete listing and rejects incomplete data', () => {
  const records = [{
    path: 'C:/photos/snow #1.jpg', name: 'snow #1.jpg', kind: 'file', size: 12,
    mtimeUtc: '2026-10-17T12:34:56.000Z', mtime: 1792240496000,
  }, {
    path: 'C:/photos/holiday', name: 'holiday', kind: 'directory', size: 0,
    mtimeUtc: '2026-10-17T12:34:56.000Z', mtime: 1792240496000,
  }];
  assert.deepEqual(JSON.parse(JSON.stringify(api.parseListing(listing(records)))), records);
  assert.throws(() => api.parseListing(JSON.stringify(records[0]) + '\n'), /incomplete|end/i);
});

test('parseListing skips warning records and reports error records', () => {
  const entry = { path: 'C:/photos/snow.jpg', name: 'snow.jpg', kind: 'file', size: 12 };
  const warning = { type: 'warning', code: 'access_denied', path: 'C:/photos/denied', message: 'Access to the folder was denied.' };
  const parsed = api.parseListing(JSON.stringify(entry) + '\n' + JSON.stringify(warning) + '\n' + JSON.stringify({ type: 'end', count: 1 }) + '\n');
  assert.deepEqual(JSON.parse(JSON.stringify(parsed)), [entry]);
  assert.deepEqual(JSON.parse(JSON.stringify(parsed.warnings)), [{ code: 'access_denied', path: 'C:/photos/denied', message: 'Access to the folder was denied.' }]);
  assert.throws(() => api.parseListing(JSON.stringify(entry) + '\n' + JSON.stringify({ type: 'error', code: 'encoding_error', message: 'Could not encode a filename.' }) + '\n'), /encoding_error.*Could not encode a filename/);
  assert.throws(() => api.parseListing(JSON.stringify({ type: 'warning', code: 'access_denied' }) + '\n' + JSON.stringify({ type: 'end', count: 0 }) + '\n'), /warning/i);
});

test('gateway sends authenticated list, read, move, copy and recycle requests', async () => {
  const calls = [];
  const gateway = api.createGateway('photo-capability', async (...args) => {
    calls.push(args);
    const [url] = args;
    if (url.endsWith('/list')) return response({ text: listing([]) });
    if (url.endsWith('/read')) return response({ bytes: [255, 216], headers: { 'X-Zhapp-Size': '2' } });
    if (url.endsWith('/copy')) return response({ text: JSON.stringify({ type: 'end', operation: 'copy', entries: 1, skipped: 0, bytes: 2 }) + '\n' });
    if (url.endsWith('/recycle')) return response({ text: JSON.stringify({ operation: 'recycle', hostMs: 1,
      results: [{ source: 'C:\\photos\\renamed.jpg', id: 'C:\\$Recycle.Bin\\S-1\\$RABC.jpg' }] }) });
    return response({ text: JSON.stringify({ operation: 'move' }) });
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
  assert.deepEqual(JSON.parse(calls[5][1].body), { paths: ['C:\\photos\\renamed.jpg'] });
});

test('recycle surfaces a per-item error from a 200 batch response', async () => {
  const gateway = api.createGateway('photo-capability', async () => response({ text: JSON.stringify({
    operation: 'recycle', hostMs: 5, results: [
      { source: 'C:\\photos\\a.jpg', error: { code: 'recycle_cancelled', message: 'The path was not recycled.' } }] }) }));
  await assert.rejects(() => gateway.recycle('C:/photos/a.jpg'), /recycle_cancelled/);
});

test('parseMutation validates the streaming copy contract', () => {
  const warning = { type: 'warning', code: 'destination_exists', path: 'C:/photos/snow.jpg', message: 'The destination already exists.' };
  const end = { type: 'end', operation: 'copy', entries: 0, skipped: 1, bytes: 0 };
  const parsed = api.parseMutation(JSON.stringify(warning) + '\n' + JSON.stringify(end) + '\n', 'copy');
  assert.deepEqual(JSON.parse(JSON.stringify(parsed.warnings)), [{ code: 'destination_exists', path: 'C:/photos/snow.jpg', message: 'The destination already exists.' }]);
  assert.equal(parsed.skipped, 1);
  assert.throws(() => api.parseMutation(JSON.stringify(end) + '\n', 'copy'), /skipped count/);
  assert.throws(() => api.parseMutation(JSON.stringify({ type: 'error', code: 'io_error', message: 'The volume is no longer available.' }) + '\n', 'copy'), /Copy aborted/);
  assert.throws(() => api.parseMutation('not json\n', 'copy'), /NDJSON/);
});

test('photo organizer markup keeps the gateway scoped and labels literal', () => {
  assert.match(html, /Content-Security-Policy/);
  assert.match(html, /connect-src 'self'/);
  assert.match(html, /img-src blob:/);
  assert.match(html, /\.textContent\b/);
  assert.match(html, /<script\s+src=["']\/__zhapp\/runtime\.js["']/i);
  assert.doesNotMatch(html, /\.innerHTML\s*=|\.insertAdjacentHTML\s*\(/);
  assert.match(html, /id="rename"/);
  assert.match(html, /id="move"/);
  assert.match(html, /id="copy"/);
  assert.match(html, /id="recycle"/);
});
