'use strict';

// Run with: node --test tests/file_browser.test.cjs
// Load the actual demo, without a DOM, so these tests exercise its public API.
const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const html = fs.readFileSync(`${__dirname}/../examples/file-browser.html`, 'utf8');
const scripts = [...html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script\s*>/gi)];
assert.equal(scripts.length, 2, 'the demo must load the built-in runtime before its inline application script');
assert.match(scripts[0][1], /src=["']\/__zhapp\/runtime\.js["']/i);
assert.doesNotMatch(scripts[1][1], /\bsrc\s*=/i);
const context = vm.createContext({
  TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, URL, URLSearchParams,
  Headers, AbortController, console, btoa,
});
vm.runInContext(scripts[1][2], context, { filename: 'file-browser.html', timeout: 2000 });
const api = context.FileBrowser;
assert.ok(api, 'the inline script must export globalThis.FileBrowser without a document');
const plain = value => JSON.parse(JSON.stringify(value));
const record = (overrides = {}) => ({
  path: 'C:/demo/caf\u00e9 #100% & notes.txt',
  name: 'caf\u00e9 #100% & notes.txt', kind: 'file', size: 17,
  mtimeUtc: '2026-10-17T12:34:56.000Z', mtime: 1792240496000,
  ...overrides,
});
const listing = records => records.map(JSON.stringify).join('\n') +
  '\n' + JSON.stringify({ type: 'end', count: records.length }) + '\n';
const header = (headers, name) => {
  if (typeof headers.get === 'function') return headers.get(name);
  const key = Object.keys(headers).find(key => key.toLowerCase() === name.toLowerCase());
  return key === undefined ? null : headers[key];
};
const response = ({ text = '', bytes = [], status = 200, headers = {} } = {}) => ({
  ok: status >= 200 && status < 300, status,
  headers: { get: name => header(headers, name) },
  text: async () => text,
  json: async () => JSON.parse(text),
  arrayBuffer: async () => Uint8Array.from(bytes).buffer,
});

test('public API has no client-side preview cap', () => {
  for (const name of ['normalizeDirectory', 'parentDirectory', 'parseListing',
    'previewKind', 'createGateway', 'decodeEditable', 'encodeEdited']) {
    assert.equal(typeof api[name], 'function', name);
  }
  assert.equal(Object.hasOwn(api, 'MAX_PREVIEW_BYTES'), false);
  assert.equal(vm.runInContext('typeof document', context), 'undefined');
});

test('markup delegates keep-alive to the built-in runtime', () => {
  assert.match(html, /script-src 'self' 'unsafe-inline'/);
  assert.doesNotMatch(html, /startKeepAlive|setInterval|\/__zhapp\/ping/);
});

test('normalizeDirectory canonicalizes absolute drive, UNC and extended paths', () => {
  const cases = [
    ['C:\\', 'C:\\'], ['C:/demo//one/.././two/', 'C:\\demo\\two'],
    ['D:\\one\\two\\..\\..\\..', 'D:\\'],
    ['C:/ \u65e5\u672c\u8a9e /caf\u00e9 #100% & notes ', 'C:\\ \u65e5\u672c\u8a9e \\caf\u00e9 #100% & notes '],
    ['\\\\server\\share\\one\\..', '\\\\server\\share'],
    ['//server/share/../../folder', '\\\\server\\share\\folder'],
    ['\\\\?\\C:\\one\\..\\two', '\\\\?\\C:\\two'],
    ['//?/C:/../../', '\\\\?\\C:\\'],
    ['\\\\?\\UNC\\server\\share\\one\\..', '\\\\?\\UNC\\server\\share'],
  ];
  for (const [input, expected] of cases) {
    assert.equal(api.normalizeDirectory(input), expected, input);
    assert.equal(api.normalizeDirectory(expected), expected, 'normalization is idempotent');
  }
});

test('normalizeDirectory rejects relative, incomplete, device and control paths', () => {
  for (const input of ['', 'relative/file', '.', '..', 'C:', 'C:relative', '/rooted',
    '\\rooted', '//server', '//server/', '//?/UNC/server', '\\\\.\\PhysicalDrive0',
    '//?/GLOBALROOT/Device/HarddiskVolume1', 'C:/bad\0name', 'C:/bad\nname']) {
    assert.throws(() => api.normalizeDirectory(input), undefined, JSON.stringify(input));
  }
});

test('parentDirectory stays at every root and round-trips child navigation', () => {
  for (const root of ['C:\\', '\\\\server\\share', '\\\\?\\C:\\', '\\\\?\\UNC\\server\\share']) {
    const prefix = root.endsWith('\\') ? root : root + '\\';
    assert.equal(api.parentDirectory(root), root);
    assert.equal(api.parentDirectory(prefix + 'child'), root);
    assert.equal(api.parentDirectory(prefix + 'child/nested'), prefix + 'child');
  }
  assert.equal(api.parentDirectory('C:/ \u65e5\u672c\u8a9e /nested'), 'C:\\ \u65e5\u672c\u8a9e ');
});

test('parseListing returns metadata and literal Unicode/reserved/hostile names', () => {
  const records = [record(), record({
    path: "C:/demo/onerror='alert(1)' & #.html",
    name: "onerror='alert(1)' & #.html", size: 0,
  }), record({ path: 'C:/demo/\u7a7a # & %', name: '\u7a7a # & %', kind: 'directory', size: 0 })];
  assert.deepEqual(plain(api.parseListing(listing(records))), records);
  assert.deepEqual(plain(api.parseListing('{"type":"end","count":0}\r\n')), []);
  assert.deepEqual(plain(api.parseListing(listing(records).replace(/\n/g, '\r\n'))), records);
});

test('parseListing rejects truncation, malformed records and inconsistent end counts', () => {
  const valid = JSON.stringify(record());
  for (const text of ['', valid + '\n', '{invalid}\n',
    valid + '\n{"type":"end","count":0}\n',
    '{"type":"end","count":-1}\n', '{"type":"end","count":"0"}\n',
    '{"type":"end","count":0}\n' + valid,
    '{"type":"end","count":0}\n{"type":"end","count":0}\n',
    listing([null]), listing([{}]), listing([record({ kind: 'unknown' })]),
    listing([record({ name: '../escape' })]), listing([record({ name: '<script>.html' })]),
    listing([record({ path: 'C:/bad\0name' })]),
    listing([record({ path: 'relative.txt' })]), listing([record({ name: 42 })]),
    listing([record({ size: -1 })]), listing([record({ size: '17' })])]) {
    assert.throws(() => api.parseListing(text), undefined, text);
  }
});

test('parseListing skips warning records and reports error records', () => {
  const warning = { type: 'warning', code: 'access_denied', path: 'C:/demo/denied', message: 'Access to the folder was denied.' };
  const parsed = api.parseListing(JSON.stringify(record()) + '\n' + JSON.stringify(warning) + '\n' + JSON.stringify({ type: 'end', count: 1 }) + '\n');
  assert.deepEqual(plain(parsed), [record()]);
  assert.deepEqual(plain(parsed.warnings), [{ code: 'access_denied', path: 'C:/demo/denied', message: 'Access to the folder was denied.' }]);
  assert.throws(() => api.parseListing(JSON.stringify(record()) + '\n' + JSON.stringify({ type: 'error', code: 'encoding_error', message: 'Could not encode a filename.' }) + '\n'), /encoding_error.*Could not encode a filename/);
  assert.throws(() => api.parseListing(JSON.stringify({ type: 'warning', code: 'access_denied' }) + '\n' + JSON.stringify({ type: 'end', count: 0 }) + '\n'), /warning/i);
  assert.deepEqual(plain(api.parseListing(JSON.stringify({ type: 'end', count: 0 }) + '\n').warnings), []);
});

test('previewKind selects safe text, HTML, raster image and binary previews', () => {
  for (const name of ['notes.txt', 'README.md', 'source.js', 'data.json', 'style.CSS',
    'drawing.svg', 'DRAWING.SVG']) assert.equal(api.previewKind(name), 'text', name);
  for (const name of ['hostile.html', 'PAGE.HTM']) assert.equal(api.previewKind(name), 'html', name);
  for (const name of ['photo.png', 'PHOTO.JPG', 'photo.jpeg', 'photo.gif', 'photo.webp']) {
    assert.equal(api.previewKind(name), 'image', name);
  }
  for (const name of ['payload.bin', 'program.exe', 'no-extension']) {
    assert.equal(api.previewKind(name), 'binary', name);
  }
});

test('gateway lists via a fixed authenticated JSON endpoint and forwards abort', async () => {
  const calls = [];
  const records = [record(), record({ kind: 'directory', name: 'nested', path: 'C:/demo/nested' })];
  const gateway = api.createGateway('test-capability', async (...args) => {
    calls.push(args);
    return response({ text: listing(records) });
  });
  const signal = new AbortController().signal;
  const directory = 'C:/ \u65e5\u672c\u8a9e /a#b% &';
  assert.deepEqual(plain(await gateway.list(directory, { signal })), records);
  const [url, options] = calls[0];
  assert.equal(url, '/__zhapp/fs/v1/list');
  assert.equal(options.method, 'POST');
  assert.equal(header(options.headers, 'Authorization'), 'Bearer test-capability');
  assert.match(header(options.headers, 'Content-Type'), /^application\/json\b/i);
  const body = JSON.parse(options.body);
  assert.equal(body.directory, api.normalizeDirectory(directory));
  assert.equal(body.glob, '*');
  assert.equal(body.recursive, false);
  assert.equal(body.includeDirectories, true);
  if (Object.hasOwn(body, 'includeReparsePoints')) assert.equal(body.includeReparsePoints, false);
  assert.equal(options.signal, signal);
  assert.equal(calls.length, 1);
  await gateway.list('C:/'); // The options argument is optional.
});

test('gateway reads to EOF with total-size metadata without URL-encoding paths', async () => {
  const calls = [];
  const gateway = api.createGateway('test-capability', async (...args) => {
    calls.push(args);
    return response({ bytes: [0, 255, 60, 128], headers: { 'X-Zhapp-Size': '4' } });
  });
  const signal = new AbortController().signal;
  const path = 'C:/caf\u00e9 #100% & notes.bin';
  const result = await gateway.read(path, { signal });
  assert.ok(result.bytes instanceof Uint8Array);
  assert.deepEqual(Array.from(result.bytes), [0, 255, 60, 128]);
  assert.equal(result.size, 4);
  const [url, options] = calls[0];
  assert.equal(url, '/__zhapp/fs/v1/read');
  assert.equal(options.method, 'POST');
  assert.equal(header(options.headers, 'Authorization'), 'Bearer test-capability');
  assert.match(header(options.headers, 'Content-Type'), /^application\/json\b/i);
  assert.deepEqual(JSON.parse(options.body), { path, offset: 0 });
  assert.equal(options.signal, signal);
  await gateway.read(path);
});

test('missing capability fails before any fetch', async () => {
  let calls = 0;
  for (const token of ['', null, undefined]) {
    for (const method of ['list', 'read']) {
      await assert.rejects(async () => {
        const gateway = api.createGateway(token, async () => { calls++; return response(); });
        await gateway[method]('C:/demo');
      }, /token|capability|gateway|launch/i);
    }
  }
  assert.equal(calls, 0);
});

test('gateway rejects invalid paths before fetching and incomplete list responses', async () => {
  let calls = 0;
  const gateway = api.createGateway('test-capability', async () => {
    calls++;
    return response({ text: JSON.stringify(record()) + '\n' });
  });
  for (const method of ['list', 'read']) {
    for (const path of ['relative', 'C:relative', '\\\\.\\PhysicalDrive0', 'C:/bad\0name']) {
      await assert.rejects(() => gateway[method](path));
    }
  }
  assert.equal(calls, 0);
  await assert.rejects(() => gateway.list('C:/demo'), /end|incomplete/i);
  assert.equal(calls, 1);
});

test('gateway accepts full 10 MiB reads and rejects invalid metadata or incomplete/mismatched bodies', async () => {
  const read = async (bytes, size) => api.createGateway('test-capability', async () => response({
    bytes, headers: size === null ? {} : { 'X-Zhapp-Size': size },
  })).read('C:/demo/payload.bin');
  const empty = await read([], '0');
  assert.equal(empty.size, 0);
  assert.equal(empty.bytes.length, 0);
  const size = 10 * 1024 * 1024;
  const full = await read(new Uint8Array(size).fill(65), String(size));
  assert.equal(full.bytes.length, size);
  assert.equal(full.bytes[size - 1], 65);
  for (const size of [null, '', '-1', 'NaN', '1.5', '9007199254740992']) {
    await assert.rejects(() => read([], size), /size|metadata|header/i);
  }
  await assert.rejects(() => read([1, 2], '1'), /size|length|limit/i);
  await assert.rejects(() => read([1, 2], '3'), /size|length|incomplete/i);
});

test('gateway reports JSON errors clearly and propagates abort failures', async () => {
  for (const method of ['list', 'read']) {
    const gateway = api.createGateway('test-capability', async () => response({
      status: 403, text: JSON.stringify({ error: {
        code: 'access_denied', message: 'Denied by regression fixture',
      } }),
    }));
    await assert.rejects(() => gateway[method]('C:/demo'), /Denied by regression fixture/i);
    const aborted = new Error('operation aborted');
    aborted.name = 'AbortError';
    const failing = api.createGateway('test-capability', async () => { throw aborted; });
    await assert.rejects(() => failing[method]('C:/demo'), error => error === aborted);
  }
});

test('demo security markup isolates HTML and renders names as text with only the built-in runtime asset', () => {
  const attributes = source => Object.fromEntries([...source.matchAll(
    /([^\s=<>]+)(?:\s*=\s*(?:"([^"]*)"|'([^']*)'|([^\s>]+)))?/g,
  )].map(match => [match[1].toLowerCase(), match[2] ?? match[3] ?? match[4] ?? '']));
  const tags = [...html.matchAll(/<(meta|iframe|script|link|img|source)\b([^>]*)>/gi)]
    .map(([, tag, attrs]) => ({ tag: tag.toLowerCase(), attrs: attributes(attrs) }));
  const csp = tags.find(({ tag, attrs }) => tag === 'meta' &&
    (attrs['http-equiv'] || '').toLowerCase() === 'content-security-policy');
  assert.ok(csp, 'a CSP meta policy is required');
  const directives = Object.fromEntries(csp.attrs.content.split(';').filter(x => x.trim())
    .map(x => { const [key, ...values] = x.trim().split(/\s+/); return [key, values]; }));
  assert.deepEqual(directives['default-src'], ["'none'"]);
  assert.deepEqual(directives['object-src'], ["'none'"]);
  assert.deepEqual(directives['base-uri'], ["'none'"]);
  const frames = tags.filter(({ tag }) => tag === 'iframe');
  assert.ok(frames.length, 'HTML previews must have a sandboxed iframe');
  for (const { attrs } of frames) {
    assert.ok(Object.hasOwn(attrs, 'sandbox'), 'preview iframe must be sandboxed');
    assert.doesNotMatch(attrs.sandbox, /allow-scripts|allow-same-origin|allow-top-navigation|allow-popups/i);
  }
  for (const { tag, attrs } of tags) {
    const asset = attrs.src || (tag === 'link' ? attrs.href : '');
    assert.ok(!asset || /^(?:data:|blob:)/i.test(asset) ||
      (tag === 'script' && asset === '/__zhapp/runtime.js'), 'only the built-in runtime may be external');
  }
  const source = scripts.map(match => match[2]).join('\n');
  assert.match(source, /\.textContent\b/, 'untrusted labels/previews must use textContent');
  assert.doesNotMatch(source, /\.(?:innerHTML|outerHTML)\s*=|\.insertAdjacentHTML\s*\(|document\.write\s*\(/);
  assert.doesNotMatch(html, /@import\b|url\(\s*['"]?https?:\/\//i);
});

// A deliberately small DOM double checks the real event handlers and race
// guards. It does not claim to test a browser's layout or sandbox engine.
function mountDemo(fetchImpl, hash = '#zhapp_token=test-capability') {
  class Element {
    constructor(tag = 'div') {
      this.tagName = tag;
      this.children = [];
      this.attributes = {};
      this.listeners = {};
      this.textContent = '';
      this.value = '';
      this.disabled = false;
      this.hidden = true;
    }
    append(...children) { this.children.push(...children); }
    replaceChildren(...children) { this.children = children; }
    setAttribute(key, value) { this.attributes[key] = value; }
    removeAttribute(key) { delete this.attributes[key]; }
    addEventListener(type, callback) { this.listeners[type] = callback; }
    cloneNode() {
      const clone = new Element(this.tagName);
      clone.attributes = { ...this.attributes };
      return clone;
    }
    async fire(type) {
      if (!this.disabled && this.listeners[type]) {
        await this.listeners[type]({ preventDefault() {} });
      }
    }
  }
  const ids = Object.fromEntries([...html.matchAll(/\bid="([^"]+)"/g)]
    .map(([, id]) => [id, new Element()]));
  ids['html-frame'].content = { firstElementChild: new Element('iframe') };
  const events = {};
  const revoked = [];
  const confirmations = [];
  const answers = [];
  class DemoURL extends URL {
    static createObjectURL() { return 'blob:demo-image'; }
    static revokeObjectURL(value) { revoked.push(value); }
  }
  const sandbox = vm.createContext({
    document: { getElementById: id => ids[id], createElement: tag => new Element(tag) },
    location: { hash }, fetch: fetchImpl, URL: DemoURL, URLSearchParams,
    TextDecoder, TextEncoder, Uint8Array, ArrayBuffer, Blob, AbortController, btoa,
    confirm: message => { confirmations.push(message); return answers.shift() ?? false; },
    addEventListener: (type, callback) => { events[type] = callback; },
  });
  for (const [, , source] of scripts) vm.runInContext(source, sandbox, { timeout: 2000 });
  const settle = () => new Promise(resolve => setImmediate(resolve));
  return {
    ids, events, revoked, settle, confirmations, answers,
    buttons: () => ids.entries.children.map(item => item.children[0]),
    label: button => button.children.find(child => child.className === 'entry-name').textContent,
    async open(path) {
      ids.directory.value = path;
      await ids['directory-form'].fire('submit');
      await settle();
    },
  };
}

test('UI navigates folders and .., selects literal text, and displays an empty directory', async () => {
  const folder = record({ path: 'C:/demo/nested', name: 'nested', kind: 'directory', size: 0 });
  const source = '<script>not executed</script> caf\u00e9';
  const file = record({ path: 'C:/demo/notes.txt', name: 'notes.txt', size: Buffer.byteLength(source) });
  const app = mountDemo(async (url, options) => {
    const body = JSON.parse(options.body);
    if (url.endsWith('/list')) {
      return response({ text: listing(body.directory.endsWith('nested') ? [] : [file, folder]) });
    }
    return response({ bytes: Buffer.from(source), headers: { 'X-Zhapp-Size': String(file.size) } });
  });
  await app.open('C:/demo');
  assert.deepEqual(app.buttons().map(app.label), ['..', 'nested', 'notes.txt']);
  await app.buttons()[2].fire('click');
  assert.equal(app.ids['file-name'].textContent, 'notes.txt');
  assert.equal(app.ids.preview.children[0].tagName, 'pre');
  assert.equal(app.ids.preview.children[0].textContent, source);
  await app.buttons()[1].fire('click');
  assert.equal(app.ids.directory.value, 'C:\\demo\\nested');
  assert.match(app.ids['directory-status'].textContent, /empty directory/i);
  assert.equal(app.ids.preview.children.length, 0);
  await app.buttons()[0].fire('click');
  assert.equal(app.ids.directory.value, 'C:\\demo');
  await app.open('C:/');
  assert.equal(app.buttons()[0].disabled, true);
});

test('UI ignores a late directory result and a late file read after new navigation', async () => {
  let finishOldList, finishRead, readSignal;
  const file = record({ path: 'C:/new/notes.txt', name: 'notes.txt', size: 3 });
  const app = mountDemo(async (url, options) => {
    const body = JSON.parse(options.body);
    if (url.endsWith('/read')) {
      readSignal = options.signal;
      return new Promise(resolve => { finishRead = resolve; });
    }
    if (body.directory === 'C:\\old') {
      return new Promise(resolve => { finishOldList = resolve; });
    }
    return response({ text: listing(body.directory === 'C:\\new' ? [file] : []) });
  });
  await app.open('C:/old');
  await app.open('C:/new');
  finishOldList(response({ text: listing([record({ name: 'stale.txt' })]) }));
  await app.settle();
  assert.deepEqual(app.buttons().map(app.label), ['..', 'notes.txt']);
  const reading = app.buttons()[1].fire('click');
  await app.open('C:/elsewhere');
  assert.equal(readSignal.aborted, true);
  finishRead(response({ bytes: [111, 108, 100], headers: { 'X-Zhapp-Size': '3' } }));
  await reading;
  assert.equal(app.ids['file-name'].textContent, 'No file selected');
  assert.equal(app.ids.preview.children.length, 0);
});

test('UI creates a locked HTML frame, rejects incomplete HTML, and revokes image URLs', async () => {
  const source = '<h1>Preview</h1><script>parent.document.body.remove()</script>';
  const files = [
    record({ path: 'C:/demo/page.html', name: 'page.html', size: Buffer.byteLength(source) }),
    record({ path: 'C:/demo/large.html', name: 'large.html', size: 3 * 1024 * 1024 }),
    record({ path: 'C:/demo/image.png', name: 'image.png', size: 1 }),
  ];
  const app = mountDemo(async (url, options) => {
    if (url.endsWith('/list')) return response({ text: listing(files) });
    const { path } = JSON.parse(options.body);
    const file = files.find(file => file.path === path);
    return response({ bytes: file.name === 'image.png' ? [0] : Buffer.from(source),
      headers: { 'X-Zhapp-Size': String(file.size) } });
  });
  await app.open('C:/demo');
  const byName = name => app.buttons().find(button => app.label(button) === name);
  await byName('page.html').fire('click');
  const frame = app.ids.preview.children[0];
  assert.equal(frame.tagName, 'iframe');
  assert.equal(frame.attributes.sandbox, '');
  assert.match(frame.srcdoc, /script-src 'none'/);
  assert.ok(frame.srcdoc.includes(source));
  assert.ok(!frame.srcdoc.includes('test-capability'));
  await byName('large.html').fire('click');
  assert.equal(app.ids.preview.children.length, 0);
  assert.match(app.ids['file-meta'].textContent, /failed/i);
  assert.match(app.ids.error.textContent, /incomplete|size/i);
  await byName('image.png').fire('click');
  assert.equal(app.ids.preview.children[0].tagName, 'img');
  assert.deepEqual(app.revoked, []);
  await byName('page.html').fire('click');
  assert.deepEqual(app.revoked, ['blob:demo-image']);
});

test('UI explains missing tokens without making network requests', async () => {
  let calls = 0;
  const app = mountDemo(async () => { calls++; }, '');
  assert.equal(app.ids['launch-notice'].hidden, false);
  assert.equal(app.ids.open.disabled, true);
  assert.equal(calls, 0);
});

test('editor round-trips UTF-8 BOM, Unicode and each uniform newline style', () => {
  for (const newline of ['\n', '\r\n', '\r']) {
    for (const bom of [false, true]) {
      const source = (bom ? '\ufeff' : '') + ['caf\u00e9', '\u96ea \ud83d\ude00', ''].join(newline);
      const bytes = new TextEncoder().encode(source);
      const format = api.decodeEditable(bytes);
      assert.deepEqual(plain(format), { text: 'caf\u00e9\n\u96ea \ud83d\ude00\n', bom, newline });
      assert.deepEqual(Array.from(api.encodeEdited(format.text, format)), Array.from(bytes));
      const edited = api.encodeEdited('changed\n\u96ea\n', format);
      assert.equal(new TextDecoder('utf-8', { ignoreBOM: true }).decode(edited),
        (bom ? '\ufeff' : '') + ['changed', '\u96ea', ''].join(newline));
    }
  }
  assert.deepEqual(plain(api.decodeEditable(new Uint8Array())), { text: '', bom: false, newline: '\n' });
});

test('editor refuses unsupported encodings, binary controls, mixed newlines and lossy saves', () => {
  for (const bytes of [Uint8Array.of(255, 254, 65, 0), Uint8Array.of(254, 255, 0, 65),
    Uint8Array.of(255), Uint8Array.of(0), new TextEncoder().encode('a\r\nb\n'),
    new TextEncoder().encode('a\u2028b')]) {
    assert.throws(() => api.decodeEditable(bytes), /read-only|encoding|newline|binary/i);
  }
  const format = { bom: false, newline: '\n' };
  assert.throws(() => api.encodeEdited('\ud800', format), /surrogate/i);
  assert.throws(() => api.encodeEdited('a\0b', format), /binary/i);
});

test('gateway replaces exact raw bytes with an authenticated UTF-8 base64url path header', async () => {
  const calls = [];
  const bytes = Uint8Array.of(239, 187, 191, 60, 62, 13, 10);
  const target = 'C:/demo/\u96ea caf\u00e9 #100% &.html';
  const signal = new AbortController().signal;
  const gateway = api.createGateway('test-capability', async (...args) => {
    calls.push(args);
    return response({ text: JSON.stringify({ bytesWritten: bytes.length, size: bytes.length, mtime: 123 }) });
  });
  assert.deepEqual(plain(await gateway.write(target, bytes, { signal, mtime: 456 })),
    { bytesWritten: bytes.length, size: bytes.length, mtime: 123 });
  const [url, options] = calls[0];
  assert.equal(url, '/__zhapp/fs/v1/write');
  assert.equal(options.method, 'PUT');
  assert.equal(options.body, bytes);
  assert.equal(options.signal, signal);
  assert.equal(header(options.headers, 'Authorization'), 'Bearer test-capability');
  assert.equal(header(options.headers, 'Content-Type'), 'application/octet-stream');
  assert.equal(header(options.headers, 'X-Zhapp-Write-Mode'), 'replace');
  assert.equal(header(options.headers, 'X-Zhapp-Mtime'), '456', 'a snapshot must ride along as the precondition');
  const pathHeader = header(options.headers, 'X-Zhapp-Path');
  assert.match(pathHeader, /^[A-Za-z0-9_-]+$/);
  assert.equal(Buffer.from(pathHeader, 'base64url').toString('utf8'), target);
  assert.equal(options.redirect, 'error');
  assert.equal(options.mode, 'same-origin');
});

test('gateway write preflight prevents invalid writes and uncertain responses are never retried', async () => {
  let calls = 0;
  const fetcher = async () => { calls++; throw new Error('test-capability connection lost'); };
  const gateway = api.createGateway('test-capability', fetcher);
  await assert.rejects(() => api.createGateway('', fetcher).write('C:/demo/file.txt', Uint8Array.of(1)), /token/i);
  await assert.rejects(() => gateway.write('relative', Uint8Array.of(1)));
  await assert.rejects(() => gateway.write('C:/demo/file.txt', 'not bytes'), /bytes/i);
  assert.equal(calls, 0);
  await assert.rejects(() => gateway.write('C:/demo/file.txt', Uint8Array.of(1)), error => {
    assert.equal(error.ambiguous, true);
    assert.ok(!error.message.includes('test-capability'));
    return true;
  });
  assert.equal(calls, 1);
  const invalid = api.createGateway('test-capability', async () => response({ text:
    JSON.stringify({ bytesWritten: 1, size: 999, mtime: 1 }) }));
  await assert.rejects(() => invalid.write('C:/demo/file.txt', Uint8Array.of(1)), /write response/i);
});

async function mountEditable({ source = 'original\n', name = 'notes.txt', totalSize, onWrite } = {}) {
  let current = typeof source === 'string' ? new TextEncoder().encode(source) : source;
  const file = record({ path: 'C:/demo/' + name, name, size: totalSize ?? current.length });
  const calls = { writes: [], reads: 0, lists: 0 };
  const app = mountDemo(async (url, options) => {
    if (url.endsWith('/list')) {
      calls.lists++;
      return response({ text: listing([file]) });
    }
    if (url.endsWith('/read')) {
      calls.reads++;
      return response({ bytes: current, headers: { 'X-Zhapp-Size': String(totalSize ?? current.length) } });
    }
    assert.equal(options.method, 'PUT');
    assert.ok(app.confirmations.at(-1).includes(file.path), 'confirm exact destination before dispatch');
    const bytes = Uint8Array.from(options.body);
    calls.writes.push(bytes);
    if (onWrite) return onWrite(bytes, calls);
    current = bytes;
    return response({ text: JSON.stringify({ bytesWritten: bytes.length, size: bytes.length, mtime: 123 }) });
  });
  await app.open('C:/demo');
  await app.buttons().find(button => app.label(button) === name).fire('click');
  return Object.assign(app, { calls, file,
    async type(text) { app.ids.editor.value = text; await app.ids.editor.fire('input'); },
  });
}

test('UI requires confirmation for every overwrite; Cancel sends no write and preserves edits', async () => {
  const app = await mountEditable({ source: '\ufefforiginal\r\n', name: '\u96ea # &.txt' });
  assert.equal(app.ids.edit.disabled, false);
  await app.ids.edit.fire('click');
  assert.equal(app.ids.editor.value, 'original\n');
  assert.equal(app.ids.save.disabled, true);
  await app.type('edited \u96ea\n');
  assert.equal(app.ids.save.disabled, false);
  app.answers.push(false);
  await app.ids.save.fire('click');
  assert.equal(app.calls.writes.length, 0);
  assert.equal(app.ids['editor-panel'].hidden, false);
  assert.equal(app.ids.editor.value, 'edited \u96ea\n');
  assert.match(app.confirmations[0], /are you sure[\s\S]*overwrite/i);
  assert.ok(app.confirmations[0].includes(app.file.path));
  app.answers.push(true);
  await app.ids.save.fire('click');
  assert.equal(app.calls.writes.length, 1);
  assert.equal(new TextDecoder('utf-8', { ignoreBOM: true }).decode(app.calls.writes[0]), '\ufeffedited \u96ea\r\n');
  assert.equal(app.ids['editor-panel'].hidden, true);
  assert.match(app.ids['file-meta'].textContent, /^Saved/);
  assert.match(app.ids.preview.children[0].textContent, /edited \u96ea/);
  await app.ids.edit.fire('click');
  assert.equal(app.ids.editor.value, 'edited \u96ea\n');
  assert.equal(app.ids.save.disabled, true);
  await app.type('another edit\n');
  app.answers.push(true);
  await app.ids.save.fire('click');
  assert.equal(app.confirmations.length, 3);
  assert.equal(app.calls.writes.length, 2);
  assert.equal(app.calls.reads, 1, 'saved source should be cached for the next Edit');
});

test('UI guards dirty navigation, cancellation, reload and pagehide without losing the buffer', async () => {
  const app = await mountEditable();
  await app.ids.edit.fire('click');
  await app.type('keep this unsaved\n');
  app.answers.push(false, false, false);
  await app.ids['cancel-edit'].fire('click');
  await app.ids.refresh.fire('click');
  await app.buttons()[0].fire('click');
  assert.equal(app.confirmations.length, 3);
  assert.equal(app.calls.lists, 1);
  assert.equal(app.ids.editor.value, 'keep this unsaved\n');
  assert.equal(app.ids['editor-panel'].hidden, false);
  let prevented = false;
  const event = { preventDefault() { prevented = true; } };
  app.events.beforeunload(event);
  assert.equal(prevented, true);
  assert.equal(event.returnValue, '');
  app.events.pagehide();
  assert.equal(app.ids.editor.value, 'keep this unsaved\n');
  app.answers.push(true);
  await app.ids['cancel-edit'].fire('click');
  assert.equal(app.ids['editor-panel'].hidden, true);
  assert.equal(app.calls.writes.length, 0);
  await app.ids.edit.fire('click');
  assert.equal(app.ids.editor.value, 'original\n');
});

test('UI retains the buffer after uncertain failure and requires fresh confirmation to retry', async () => {
  const app = await mountEditable({ onWrite: async (bytes, calls) => {
    if (calls.writes.length === 1) throw new Error('test-capability network disconnected');
    return response({ text: JSON.stringify({ bytesWritten: bytes.length, size: bytes.length, mtime: 1 }) });
  } });
  await app.ids.edit.fire('click');
  await app.type('retain this\n');
  app.answers.push(true);
  await app.ids.save.fire('click');
  await app.settle();
  assert.equal(app.calls.writes.length, 1, 'never retry automatically');
  assert.equal(app.ids.editor.value, 'retain this\n');
  assert.equal(app.ids['editor-panel'].hidden, false);
  assert.equal(app.ids.save.disabled, false);
  assert.equal(app.ids.error.hidden, false);
  assert.match(app.ids.error.textContent, /may have changed[\s\S]*no automatic retry/i);
  assert.ok(!app.ids.error.textContent.includes('test-capability'));
  app.answers.push(false);
  await app.ids.save.fire('click');
  assert.equal(app.calls.writes.length, 1);
  app.answers.push(true);
  await app.ids.save.fire('click');
  assert.equal(app.calls.writes.length, 2);
  assert.equal(app.confirmations.length, 3);
  assert.equal(app.ids.error.hidden, true);
  assert.match(app.ids['file-meta'].textContent, /^Saved/);
});

test('a 412 conflict is reported without a blind retry and keeps the buffer', async () => {
  const app = await mountEditable({ onWrite: async () => response({
    status: 412, text: JSON.stringify({ error: { code: 'mtime_mismatch', message: 'The file was modified after the client snapshot.' } }),
    headers: { 'X-Zhapp-Mtime': '999' },
  }) });
  await app.ids.edit.fire('click');
  await app.type('conflicting edit\n');
  app.answers.push(true);
  await app.ids.save.fire('click');
  await app.settle();
  assert.equal(app.calls.writes.length, 1, 'a conflict must never be retried automatically');
  assert.equal(app.ids.editor.value, 'conflicting edit\n');
  assert.equal(app.ids['editor-panel'].hidden, false);
  assert.match(app.ids['file-meta'].textContent, /^Save blocked/);
  assert.match(app.ids.error.textContent, /changed on disk[\s\S]*nothing was written/i);
  assert.doesNotMatch(app.ids.error.textContent, /may have changed/i, 'a 412 provably wrote nothing');
});

test('UI serializes saves and blocks handler-level navigation until the write resolves', async () => {
  let finish;
  const app = await mountEditable({ onWrite: bytes => new Promise(resolve => {
    finish = () => resolve(response({ text: JSON.stringify({ bytesWritten: bytes.length, size: bytes.length, mtime: 1 }) }));
  }) });
  await app.ids.edit.fire('click');
  await app.type('pending save\n');
  app.answers.push(true);
  const pending = app.ids.save.fire('click');
  assert.equal(app.ids.editor.disabled, true);
  assert.equal(app.ids.save.disabled, true);
  assert.equal(app.ids['cancel-edit'].disabled, true);
  assert.equal(app.ids.refresh.disabled, true);
  // Deliberately bypass disabled controls to check the handler guards too.
  await app.ids.save.listeners.click();
  await app.buttons()[0].listeners.click();
  await app.ids['cancel-edit'].listeners.click();
  await app.open('C:/elsewhere');
  assert.equal(app.calls.lists, 1);
  assert.equal(app.calls.writes.length, 1);
  assert.equal(app.confirmations.length, 1);
  app.events.pagehide();
  assert.equal(app.ids.editor.value, 'pending save\n');
  finish();
  await pending;
  assert.equal(app.ids.editor.disabled, false);
  assert.equal(app.ids.edit.disabled, false);
  assert.equal(app.ids['editor-panel'].hidden, true);
  assert.match(app.ids['file-meta'].textContent, /^Saved/);
});

test('UI keeps binary, image, UTF-16, invalid UTF-8 and mixed-newline files read-only', async () => {
  for (const fixture of [
    { name: 'file.bin', source: Uint8Array.of(1, 2) },
    { name: 'file.png', source: Uint8Array.of(1, 2) },
    { name: 'file.txt', source: Uint8Array.of(255, 254, 65, 0) },
    { name: 'file.txt', source: Uint8Array.of(255) },
    { name: 'file.txt', source: 'mixed\r\nnewlines\n' },
    { name: 'file.txt', source: 'a\0b' },
  ]) {
    const app = await mountEditable(fixture);
    assert.equal(app.ids.edit.disabled, true, fixture.name);
    assert.match(app.ids['file-meta'].textContent, /read-only/i);
    await app.ids.edit.listeners.click();
    assert.equal(app.ids['editor-panel'].hidden, true);
    assert.equal(app.calls.writes.length, 0);
  }
});

test('UI edits empty files and HTML source', async () => {
  const app = await mountEditable({ source: '', name: 'page.html' });
  await app.ids.edit.fire('click');
  assert.equal(app.ids.editor.value, '');
  await app.type('<h1>Edited</h1>');
  app.answers.push(true);
  await app.ids.save.fire('click');
  assert.equal(app.ids.preview.children[0].tagName, 'iframe');
  assert.equal(app.ids.preview.children[0].attributes.sandbox, '');
  assert.match(app.ids.preview.children[0].srcdoc, /<h1>Edited<\/h1>/);
  await app.ids.edit.fire('click');
  await app.type('');
  app.answers.push(true);
  await app.ids.save.fire('click');
  assert.equal(app.calls.writes.length, 2);
  assert.equal(app.calls.writes[1].length, 0);
});

test('UI displays, edits and confirmation-saves an entire 10 MiB text file including its tail', async () => {
  const suffix = '\nLAST-LINE\n';
  const source = 'a'.repeat(10 * 1024 * 1024 - suffix.length) + suffix;
  const app = await mountEditable({ source, name: 'diagnostic.txt' });
  assert.equal(app.ids.preview.children[0].textContent, source);
  assert.match(app.ids['file-meta'].textContent, /complete text preview/i);
  assert.equal(app.ids.edit.disabled, false);
  await app.ids.edit.fire('click');
  assert.equal(app.ids.editor.value, source);
  const edited = source.slice(0, -suffix.length) + '\nEDITED-END\n';
  await app.type(edited);
  app.answers.push(true);
  await app.ids.save.fire('click');
  assert.equal(app.calls.writes.length, 1);
  const saved = new TextDecoder().decode(app.calls.writes[0]);
  assert.equal(saved, edited);
  assert.equal(app.ids.preview.children[0].textContent, edited);
  assert.equal(app.confirmations.length, 1);
});

test('UI displays binary hex beyond the old 4 KiB cutoff', async () => {
  const bytes = new Uint8Array(4096 + 32).fill(65);
  bytes.set(new TextEncoder().encode('ENDMARK!'), bytes.length - 8);
  const app = await mountEditable({ source: bytes, name: 'diagnostic.bin' });
  const hex = app.ids.preview.children[0].textContent;
  assert.ok(hex.includes('00001010'));
  assert.ok(hex.includes('ENDMARK!'));
  assert.match(app.ids['file-meta'].textContent, /complete hex preview/i);
});

test('gateway read surfaces the server limit instead of retrying with a truncated range', async () => {
  let calls = 0;
  const gateway = api.createGateway('test-capability', async (url, options) => {
    calls++;
    assert.equal(Object.hasOwn(JSON.parse(options.body), 'length'), false);
    return response({ status: 413, text: JSON.stringify({ error: {
      code: 'read_limit', message: 'The requested read is too large.',
    } }) });
  });
  await assert.rejects(() => gateway.read('C:/demo/too-large.txt'), /413.*read_limit/i);
  assert.equal(calls, 1);
});
