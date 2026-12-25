'use strict';

// Run with: node --test tests/api_demo.test.cjs
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(`${__dirname}/../examples/api-demo.html`, 'utf8');
const apiDoc = fs.readFileSync(`${__dirname}/../API onboarding.md`, 'utf8');
const permissions = fs.readFileSync(`${__dirname}/../examples/api-demo.permissions`, 'utf8');
const scripts = [...html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script\s*>/gi)];
assert.equal(scripts.length, 2, 'the API demo must contain the runtime and adapter scripts');
assert.match(scripts[0][1], /\bsrc=["']\/__zhapp\/runtime\.js["']/i);
assert.doesNotMatch(scripts[1][1], /\bsrc\s*=/i);
const context = vm.createContext({
  TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, URLSearchParams, AbortController, console,
  btoa: value => Buffer.from(value, 'binary').toString('base64'),
  atob: value => Buffer.from(value, 'base64').toString('binary'),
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

test('extracts only hash token metadata', () => {
  assert.equal(api.tokenFromHash('#zhapp_token=secret%20value&zhapp_idle_timeout=45'), 'secret value');
  assert.equal(api.tokenFromHash('?zhapp_token=wrong'), '');
});

test('gateway covers list, read, native pickers, write, mkdir, move, copy and recycle with authenticated same-origin requests', async () => {
  const calls = [];
  const records = [{ path: 'C:\\demo\\notes.txt', name: 'notes.txt', kind: 'file', size: 3 }];
  const gateway = api.createGateway('test-token', async (...args) => {
    calls.push(args);
    const [url] = args;
    if (url.endsWith('/list')) return response({ text: listing(records) });
    if (url.endsWith('/read')) {
      const body = JSON.parse(args[1].body);
      if (body.length === 0) return response({ bytes: [], headers: {
        'X-Zhapp-Path': 'QzpcZGVtb1xub3Rlcy50eHQ', 'X-Zhapp-Size': '3', 'X-Zhapp-Mtime': '1',
      } });
      return response({ bytes: [97, 98, 99], headers: {
        'X-Zhapp-Path': 'QzpcZGVtb1xub3Rlcy50eHQ', 'X-Zhapp-Size': '3', 'X-Zhapp-Mtime': '1',
      } });
    }
    if (url.endsWith('/open')) return response({ bytes: [0, 255, 10], headers: {
      'X-Zhapp-Path': 'QzpcZGVtb1xwaWNrZWQuYmlu', 'X-Zhapp-Size': '3', 'X-Zhapp-Mtime': '123',
    } });
    if (url.endsWith('/folder')) return response({ text: JSON.stringify({ operation: 'folder', path: 'C:\\demo\\folder' }) });
    if (url.endsWith('/save')) return response({ text: JSON.stringify({ operation: 'save', path: 'C:\\demo\\saved.bin', bytesWritten: 3, size: 3, mtime: 1 }) });
    if (url.endsWith('/write')) return response({ text: JSON.stringify({ bytesWritten: 3, size: 3, mtime: 1 }) });
    if (url.endsWith('/copy')) return response({ text:
      JSON.stringify({ type: 'progress', entries: 0, bytes: 0 }) + '\n' +
      JSON.stringify({ type: 'end', operation: 'copy', source: 'C:\\demo\\moved.txt', destination: 'C:\\backup\\moved.txt', entries: 1, skipped: 0, bytes: 3 }) + '\n' });
    if (url.endsWith('/recycle')) return response({ text: JSON.stringify({ operation: 'recycle', hostMs: 1,
      results: [{ source: 'C:\\demo\\moved.txt', id: 'C:\\$Recycle.Bin\\S-1\\$RABC.txt' }] }) });
    return response({ text: JSON.stringify({ operation: url.split('/').pop() }) });
  });
  const signal = new AbortController().signal;
  assert.deepEqual(JSON.parse(JSON.stringify(await gateway.list('C:/demo', { signal, listOptions: {
    glob: '**/*.txt', recursive: true, includeDirectories: false, includeReparsePoints: true,
  } }))), records);
  assert.deepEqual(JSON.parse(JSON.stringify(await gateway.read('C:/demo/notes.txt', { signal }))), {
    bytes: { '0': 97, '1': 98, '2': 99 }, size: 3, path: 'C:\\demo\\notes.txt', mtime: 1,
  });
  assert.deepEqual(JSON.parse(JSON.stringify(await gateway.stat('C:/demo/notes.txt', { signal }))), {
    path: 'C:\\demo\\notes.txt', size: 3, mtime: 1,
  });
  const filter = 'Markdown (*.md)\0*.md\0Text (*.txt)\0*.txt';
  const opened = await gateway.open('C:/demo', 'picked.bin', { signal, filter });
  assert.deepEqual(Array.from(opened.bytes), [0, 255, 10]);
  assert.deepEqual({ path: opened.path, size: opened.size, mtime: opened.mtime }, { path: 'C:\\demo\\picked.bin', size: 3, mtime: 123 });
  assert.deepEqual(await gateway.folder('C:/demo', { signal }), { operation: 'folder', path: 'C:\\demo\\folder' });
  await gateway.save('C:/demo', 'saved.bin', Uint8Array.of(1, 2, 3), { signal, filter });
  await gateway.write('C:/demo/notes.txt', Uint8Array.of(97, 98, 99), { signal });
  await gateway.mkdir('C:/demo/new', { signal });
  await gateway.move('C:/demo/notes.txt', 'C:/demo/moved.txt', { signal });
  assert.deepEqual(JSON.parse(JSON.stringify(await gateway.copy('C:/demo/moved.txt', 'C:/backup/moved.txt', { signal }))), {
    type: 'end', operation: 'copy', source: 'C:\\demo\\moved.txt', destination: 'C:\\backup\\moved.txt',
    entries: 1, skipped: 0, bytes: 3, warnings: [],
  });
  await gateway.recycle('C:/demo/moved.txt', { signal });
  assert.deepEqual(calls.map(([url]) => url), [
    '/__zhapp/fs/v1/list', '/__zhapp/fs/v1/read', '/__zhapp/fs/v1/read', '/__zhapp/fs/v1/open', '/__zhapp/fs/v1/folder',
    '/__zhapp/fs/v1/save', '/__zhapp/fs/v1/write', '/__zhapp/fs/v1/mkdir',
    '/__zhapp/fs/v1/move', '/__zhapp/fs/v1/copy', '/__zhapp/fs/v1/recycle',
  ]);
  for (const [, options] of calls) {
    assert.equal(options.mode, 'same-origin');
    assert.equal(options.headers.Authorization, 'Bearer test-token');
    assert.equal(options.signal, signal);
  }
    assert.deepEqual(JSON.parse(calls[0][1].body), { directory: 'C:\\demo', glob: '**/*.txt', recursive: true, includeDirectories: false, includeReparsePoints: true });
    assert.deepEqual(JSON.parse(calls[2][1].body), { path: 'C:\\demo\\notes.txt', offset: 0, length: 0 });
    assert.deepEqual(JSON.parse(calls[3][1].body), { directory: 'C:\\demo', name: 'picked.bin', filter });
    assert.deepEqual(JSON.parse(calls[4][1].body), { directory: 'C:\\demo' });
    assert.deepEqual(Array.from(calls[5][1].body), [1, 2, 3]);
    assert.equal(Buffer.from(calls[5][1].headers['X-Zhapp-Dialog-Directory'], 'base64url').toString(), 'C:\\demo');
    assert.equal(Buffer.from(calls[5][1].headers['X-Zhapp-Dialog-Name'], 'base64url').toString(), 'saved.bin');
    assert.equal(Buffer.from(calls[5][1].headers['X-Zhapp-Dialog-Filter'], 'base64url').toString(), filter);
    assert.match(calls[6][1].headers['X-Zhapp-Path'], /^[A-Za-z0-9_-]+$/);
    assert.equal(Buffer.from(calls[6][1].headers['X-Zhapp-Path'], 'base64url').toString(), 'C:\\demo\\notes.txt');
    assert.deepEqual(JSON.parse(calls[7][1].body), { path: 'C:\\demo\\new' });
    assert.deepEqual(JSON.parse(calls[8][1].body), { source: 'C:\\demo\\notes.txt', destination: 'C:\\demo\\moved.txt', overwrite: false });
    assert.equal(JSON.parse(calls[9][1].body).destination, 'C:\\backup\\moved.txt');
    assert.deepEqual(JSON.parse(calls[10][1].body), { paths: ['C:\\demo\\moved.txt'] });
});

test('recycle is batch-only and surfaces a per-item error from a 200 response', async () => {
  const bodies = [];
  const gateway = api.createGateway('test-token', async (url, options) => {
    bodies.push(JSON.parse(options.body));
    return response({ text: JSON.stringify({ operation: 'recycle', hostMs: 5, results: [
      { source: 'C:\\demo\\x.txt', error: { code: 'not_recycled', message: 'gone but not in the bin', hresult: 2147942405 } }] }) });
  });
  await assert.rejects(() => gateway.recycle('C:/demo/x.txt'), /not_recycled/);
  assert.deepEqual(bodies, [{ paths: ['C:\\demo\\x.txt'] }]);
});

test('gateway demonstrates raw writes, application storage, ping and authenticated restart diagnostics', async () => {
  const calls = [];
  const gateway = api.createGateway('test-token', async (...args) => {
    calls.push(args);
    const [url, options] = args;
    if (url === '/__zhapp/fs/v1/write') return response({ text: JSON.stringify({ bytesWritten: 3, size: 3, mtime: 1 }) });
    if (url === '/__zhapp/fs/v1/move') return response({ text: JSON.stringify({ operation: 'move' }) });
    if (url === '/__zhapp/storage' && options.method === 'GET') return response({ bytes: [123, 125], headers: { 'X-Zhapp-Size': '2', 'X-Zhapp-Mtime': '2' } });
    if (url === '/__zhapp/storage' && options.method === 'PUT') return response({ text: JSON.stringify({ bytesWritten: 2, size: 2, mtime: 3 }) });
    if (url === '/__zhapp/ping') return response({});
    if (url === '/__zhapp/restart-command') return response({ text: 'zhapp.exe demo.html --resume-token' });
    throw new Error('unexpected API demo call: ' + url);
  });
  const signal = new AbortController().signal;
  await gateway.write('C:/demo/a.txt', Uint8Array.of(1, 2, 3), { signal, mode: 'append' });
  await gateway.move('C:/demo/a.txt', 'C:/demo/b.txt', { signal, overwrite: true });
  assert.deepEqual(JSON.parse(JSON.stringify(await gateway.storageLoad({ signal }))), {
    bytes: { '0': 123, '1': 125 }, size: 2, path: '', mtime: 2,
  });
  await gateway.storageSave(Uint8Array.of(9, 8), { signal });
  const ping = await gateway.ping({ signal });
  assert.equal(ping.status, 200);
  assert.equal(ping.bytes.length, 0);
  const restart = await gateway.restartCommand({ signal });
  assert.equal(restart.status, 200);
  assert.equal(restart.command, 'zhapp.exe demo.html --resume-token');
  assert.equal(calls[0][1].headers['X-Zhapp-Write-Mode'], 'append');
  assert.deepEqual(JSON.parse(calls[1][1].body).overwrite, true);
  assert.equal(calls[2][1].headers.Authorization, 'Bearer test-token');
  assert.equal(calls[4][1].headers.Authorization, undefined);
  assert.equal(calls[5][1].headers.Authorization, 'Bearer test-token');
});

test('a 412 write re-reads for a fresh mtime and reports the conflict without retrying', async () => {
  const calls = [];
  const gateway = api.createGateway('test-token', async (...args) => {
    calls.push(args);
    const [url] = args;
    if (url.endsWith('/write')) return response({ status: 412, text: JSON.stringify({
      error: { code: 'mtime_mismatch', message: 'The file was modified after the client snapshot.' },
    }), headers: { 'X-Zhapp-Mtime': '500' } });
    if (url.endsWith('/read')) return response({ bytes: [], headers: {
      'X-Zhapp-Path': 'QzpcZGVtb1xub3Rlcy50eHQ', 'X-Zhapp-Size': '0', 'X-Zhapp-Mtime': '500',
    } });
    throw new Error('unexpected call: ' + url);
  });
  await assert.rejects(
    () => gateway.write('C:/demo/notes.txt', Uint8Array.of(1), { mtime: 400 }),
    error => {
      assert.equal(error.status, 412);
      assert.match(error.message, /mtime conflict/);
      assert.match(error.message, /500/, 'the fresh snapshot is surfaced');
      assert.doesNotMatch(error.message, /test-token/);
      return true;
    });
  assert.equal(calls.filter(([url]) => url.endsWith('/write')).length, 1, 'never retry the write');
  assert.equal(calls.filter(([url]) => url.endsWith('/read')).length, 1, 'one re-read for the fresh value');
});

test('storage load uses an authenticated path-free GET and preserves opaque bytes', async () => {
  let call;
  const gateway = api.createGateway('storage-token', async (...args) => {
    call = args;
    return response({ bytes: [0, 255, 10], headers: { 'X-Zhapp-Size': '3', 'X-Zhapp-Mtime': '4' } });
  });

  const result = await gateway.storageLoad();

  assert.deepEqual(Array.from(result.bytes), [0, 255, 10]);
  assert.equal(result.size, 3);
  assert.equal(call[0], '/__zhapp/storage');
  assert.equal(call[1].method, 'GET');
  assert.equal(call[1].headers.Authorization, 'Bearer storage-token');
  assert.equal(call[1].headers['X-Zhapp-Path'], undefined);
});

test('storage save sends opaque bytes to the authenticated path-free PUT endpoint', async () => {
  let call;
  const gateway = api.createGateway('storage-token', async (...args) => {
    call = args;
    return response({ text: JSON.stringify({ bytesWritten: 3, size: 3, mtime: 5 }) });
  });
  const bytes = Uint8Array.of(0, 255, 10);

  const result = await gateway.storageSave(bytes);

  assert.deepEqual(result, { bytesWritten: 3, size: 3, mtime: 5 });
  assert.equal(call[0], '/__zhapp/storage');
  assert.equal(call[1].method, 'PUT');
  assert.deepEqual(Array.from(call[1].body), [0, 255, 10]);
  assert.equal(call[1].headers['Content-Type'], 'application/octet-stream');
  assert.equal(call[1].headers.Authorization, 'Bearer storage-token');
  assert.equal(call[1].headers['X-Zhapp-Path'], undefined);
  assert.equal(call[1].headers['X-Zhapp-Write-Mode'], undefined);
});

test('clipboard load and save use the authenticated text endpoint without permission prompts', async () => {
  let loadCall;
  let saveCall;
  const gateway = api.createGateway('clipboard-token', async (...args) => {
    const [url] = args;
    if (url === '/__zhapp/clipboard/v1/text' && args[1] && args[1].method === 'GET') {
      loadCall = args;
      return response({ text: 'hello-clip' });
    }
    if (url === '/__zhapp/clipboard/v1/text' && args[1] && args[1].method === 'PUT') {
      saveCall = args;
      return response({ text: JSON.stringify({ bytesWritten: 4 }) });
    }
    throw new Error('unexpected clipboard call: ' + url);
  });

  const loaded = await gateway.clipboardLoad();
  assert.equal(loaded.text, 'hello-clip');
  assert.equal(loadCall[1].method, 'GET');
  assert.equal(loadCall[1].headers.Authorization, 'Bearer clipboard-token');

  const saved = await gateway.clipboardSave('clip');
  assert.deepEqual(saved, { bytesWritten: 4 });
  assert.equal(saveCall[0], '/__zhapp/clipboard/v1/text');
  assert.equal(saveCall[1].method, 'PUT');
  assert.equal(saveCall[1].headers['Content-Type'], 'text/plain; charset=utf-8');
  assert.equal(saveCall[1].headers.Authorization, 'Bearer clipboard-token');
  await assert.rejects(() => gateway.clipboardSave(42), /string/);
});

test('gateway stats batches arbitrary paths in one round-trip with per-entry errors', async () => {
  const gateway = api.createGateway('test-token', async (...args) => {
    const [url, options] = args;
    assert.equal(url, '/__zhapp/fs/v1/stats');
    assert.deepEqual(JSON.parse(options.body), { paths: ['C:\\demo\\a.txt', 'C:\\demo\\missing.txt'] });
    return response({ text: JSON.stringify({ path: 'C:\\demo\\a.txt', name: 'a.txt', kind: 'file', size: 3, mtime: 1, ctime: 1, atime: 2, attributes: 32, readonly: false, hidden: false, system: false, reparse: false }) + '\n' +
      JSON.stringify({ path: 'C:\\demo\\missing.txt', error: { code: 'not_found', message: 'The file was not found.', status: 404 } }) + '\n' +
      JSON.stringify({ type: 'end', count: 2 }) + '\n' });
  });
  const records = await gateway.stats(['C:/demo/a.txt', 'C:/demo/missing.txt']);
  assert.equal(records.length, 2);
  assert.equal(records[0].size, 3);
  assert.equal(records[0].ctime, 1);
  assert.equal(records[1].error.code, 'not_found');
  await assert.rejects(() => gateway.stats([]), /non-empty/);
  await assert.rejects(() => gateway.stats(['relative.txt']), /absolute/i);
});

test('parseListing skips warning records and reports error records', () => {
  const entry = { path: 'C:\\demo\\notes.txt', name: 'notes.txt', kind: 'file', size: 3 };
  const warning = { type: 'warning', code: 'access_denied', path: 'C:\\demo\\denied', message: 'Access to the folder was denied.' };
  const parsed = api.parseListing(JSON.stringify(entry) + '\n' + JSON.stringify(warning) + '\n' + JSON.stringify({ type: 'end', count: 1 }) + '\n');
  assert.deepEqual(JSON.parse(JSON.stringify(parsed)), [entry]);
  assert.deepEqual(JSON.parse(JSON.stringify(parsed.warnings)), [{ code: 'access_denied', path: 'C:\\demo\\denied', message: 'Access to the folder was denied.' }]);
  assert.throws(() => api.parseListing(JSON.stringify(entry) + '\n' + JSON.stringify({ type: 'error', code: 'encoding_error', message: 'Could not encode a filename.' }) + '\n'), /encoding_error.*Could not encode a filename/);
  assert.throws(() => api.parseListing(JSON.stringify({ type: 'warning', code: 'access_denied' }) + '\n' + JSON.stringify({ type: 'end', count: 0 }) + '\n'), /warning/i);
});

test('parseMutation collects warnings, tolerates progress and enforces the end contract', () => {
  const warning = { type: 'warning', code: 'reparse_point_skipped', path: 'C:\\demo\\link', message: 'Reparse points are not copied.' };
  const end = { type: 'end', operation: 'copy', source: 'C:\\demo', destination: 'C:\\backup', entries: 3, skipped: 1, bytes: 10 };
  const parsed = api.parseMutation(
    JSON.stringify({ type: 'progress', entries: 1, bytes: 4 }) + '\n' +
    JSON.stringify(warning) + '\n' + JSON.stringify(end) + '\n', 'copy');
  assert.deepEqual(JSON.parse(JSON.stringify(parsed)),
    { ...end, warnings: [{ code: 'reparse_point_skipped', path: 'C:\\demo\\link', message: 'Reparse points are not copied.' }] });
  assert.throws(() => api.parseMutation(JSON.stringify(end) + '\n', 'delete'), /malformed end record/);
  assert.throws(() => api.parseMutation(JSON.stringify({ type: 'error', code: 'io_error', message: 'The volume is no longer available.' }) + '\n', 'copy'), /io_error.*no longer available/);
  assert.throws(() => api.parseMutation(JSON.stringify(warning) + '\n', 'copy'), /missing final end record/);
  assert.throws(() => api.parseMutation(JSON.stringify(end) + '\n' + JSON.stringify(end) + '\n', 'copy'), /after the end record/);
  assert.throws(() => api.parseMutation(JSON.stringify({ type: 'warning', code: 'x' }) + '\n' + JSON.stringify({ ...end, skipped: 1 }) + '\n', 'copy'), /warning/i);
  assert.throws(() => api.parseMutation(JSON.stringify(warning) + '\n' + JSON.stringify({ ...end, skipped: 0 }) + '\n', 'copy'), /skipped count/);
});

test('invalid paths and missing tokens fail before gateway fetch', async () => {
  let calls = 0;
  const fetcher = async () => { calls++; return response({ text: listing([]) }); };
  for (const path of ['', 'relative.txt', 'C:relative', '/rooted', 'C:/bad\0name']) await assert.rejects(() => api.createGateway('token', fetcher).list(path));
  await assert.rejects(() => api.createGateway('', fetcher).read('C:/demo/a.txt'), /token|launch/i);
  assert.equal(calls, 0);
});

test('dialog filters are paired, NUL-separated values and reject malformed input', async () => {
  let call;
  const gateway = api.createGateway('token', async (...args) => { call = args; return response({ bytes: [], headers: { 'X-Zhapp-Size': '0', 'X-Zhapp-Mtime': '1', 'X-Zhapp-Path': 'QzpcZGVtb1xh' } }); });
  const filter = 'Markdown (*.md)\0*.md\0Text (*.txt)\0*.txt';
  await gateway.open('C:/demo', 'a.txt', { filter });
  assert.equal(JSON.parse(call[1].body).filter, filter);
  await assert.rejects(() => gateway.open('C:/demo', 'a.txt', { filter: 'Markdown (*.md)' }), /filter/i);
  await assert.rejects(() => gateway.save('C:/demo', 'a.txt', Uint8Array.of(1), { filter: 'Markdown (*.md)\0' }), /filter/i);
});

test('markup delegates keep-alive and recovery to the built-in runtime without permanent delete', () => {
  assert.match(html, /Content-Security-Policy/);
  assert.match(html, /script-src 'self' 'unsafe-inline'/);
  assert.match(html, /connect-src 'self'/);
  assert.match(html, /<script\s+src=["']\/__zhapp\/runtime\.js["']\s*><\/script>/i);
  assert.match(html, /\/__zhapp\/fs\/v1\//);
  for (const id of ['open-form', 'folder-form', 'save-form', 'stat-form', 'stat-path', 'stats-form', 'stats-paths', 'storage-load-form', 'storage-save-form', 'storage-text', 'clipboard-load-form', 'clipboard-save-form', 'clipboard-text', 'ping-form', 'restart-command-form', 'list-glob', 'list-recursive', 'list-directories', 'list-reparse', 'write-mode', 'overwrite-destination', 'open-directory', 'open-name', 'open-filter', 'folder-directory', 'save-directory', 'save-name', 'save-filter', 'save-text']) {
    assert.match(html, new RegExp(`id=["']${id}["']`));
  }
  assert.match(scripts[1][2], /gateway\.open\(/);
  assert.match(scripts[1][2], /gateway\.stat\(/);
  assert.match(scripts[1][2], /length: 0/);
  assert.match(scripts[1][2], /gateway\.folder\(/);
  assert.match(scripts[1][2], /gateway\.save\(/);
  assert.match(scripts[1][2], /gateway\.storageLoad\(/);
  assert.match(scripts[1][2], /gateway\.storageSave\(/);
  assert.match(scripts[1][2], /gateway\.clipboardLoad\(/);
  assert.match(scripts[1][2], /gateway\.clipboardSave\(/);
  assert.match(scripts[1][2], /gateway\.ping\(/);
  assert.match(scripts[1][2], /gateway\.restartCommand\(/);
  assert.match(scripts[1][2], /includeReparsePoints/);
  assert.match(scripts[1][2], /X-Zhapp-Write-Mode/);
  assert.match(scripts[1][2], /overwrite: !!overwrite/);
  assert.match(scripts[1][2], /save-form[^\n]*runRequest\(\(\) => gateway\.save/);
  assert.doesNotMatch(scripts[1][2], /byId\('save-form'\)[^\n]*runMutation/);
  assert.match(scripts[1][2], /X-Zhapp-Dialog-Directory/);
  assert.match(scripts[1][2], /X-Zhapp-Dialog-Name/);
  assert.match(scripts[1][2], /X-Zhapp-Dialog-Filter/);
  assert.doesNotMatch(html, /\/__zhapp\/fs\/v1\/delete/);
  assert.doesNotMatch(html, /id="keepalive"|id="failure"|id="restart-command"/);
  assert.match(scripts[1][2], /\/__zhapp\/ping|restart-command/);
  assert.doesNotMatch(html, /\.innerHTML\s*=|\.insertAdjacentHTML\s*\(/);
});

test('API onboarding document covers the complete endpoint map and agent safety rules', () => {
  for (const path of ['/__zhapp/runtime.js', '/__zhapp/ping', '/__zhapp/restart-command', '/__zhapp/clipboard/v1/text', '/__zhapp/fs/v1/list', '/__zhapp/fs/v1/read', '/__zhapp/fs/v1/open', '/__zhapp/fs/v1/folder', '/__zhapp/fs/v1/write', '/__zhapp/fs/v1/save', '/__zhapp/fs/v1/mkdir', '/__zhapp/fs/v1/move', '/__zhapp/fs/v1/copy', '/__zhapp/fs/v1/recycle', '/__zhapp/fs/v1/drives', '/__zhapp/fs/v1/host', '/__zhapp/fs/v1/bin', '/__zhapp/fs/v1/restore', '/__zhapp/fs/v1/empty-bin', '/__zhapp/fs/v1/delete', '/__zhapp/fs/v1/shell-open', '/__zhapp/fs/v1/reveal', '/__zhapp/fs/v1/verbs', '/__zhapp/fs/v1/shell-exec', '/__zhapp/fs/v1/process', '/__zhapp/storage']) {
    assert.match(apiDoc, new RegExp(path.replace(/[.*+?^${}()|[\]\\]/g, '\\$&')));
  }
  assert.match(apiDoc, /zero-byte|stat-like/i);
  assert.match(apiDoc, /do not.*automatically retry|must not automatically retry/i);
  assert.match(apiDoc, /Content-Length/);
  assert.match(apiDoc, /loopback/);
  assert.match(apiDoc, /examples\/api-demo\.html/);
  assert.match(apiDoc, /TypeScript.*not.*compiled|not.*compiled.*TypeScript/is);
  assert.match(apiDoc, /localStorage/);
  assert.match(apiDoc, /random\s+HTTP\s+port/i);
  assert.match(apiDoc, /__zhapp\/storage/);
});

test('API demo declares startup filesystem permissions beside the entrypoint', () => {
  assert.match(permissions, /(^|\n)read=true\s*(\n|$)/);
  assert.match(permissions, /(^|\n)write=true\s*(\n|$)/);
  assert.match(permissions, /(^|\n)scope=all_fixed_local_drives\s*(\n|$)/);
});
