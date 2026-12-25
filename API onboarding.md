# zhapp local HTTP API

This document is the onboarding contract for agents and browser applications
using a `zhapp` page. It describes the built-in lifecycle endpoints, the
authenticated filesystem gateway, and the per-application storage endpoint.

The runnable examples are in `examples/api-demo.html`. That page is intended
to be a small smoke-test client as well as a copyable example. It demonstrates
each endpoint at least once, while this document explains parameters, response
shapes, limits, permissions, and failure behavior in detail.

## Start here: the supported client model

Read `examples/api-demo.html` end-to-end before creating a client. It is the
canonical, fully worked-out browser example: it shows token extraction,
same-origin requests, raw-byte handling, response validation, confirmations,
and every endpoint in this document. Copy its small helpers or its request
patterns rather than inventing a native or server-side integration.

An application shipped for `zhapp` is a browser application:

- Ship an HTML entrypoint with browser CSS and JavaScript. The server serves
  that page (or an archive containing it); it does not run application code.
- Use browser APIs such as `fetch`, `TextEncoder`, and `TextDecoder`. Include
  `/__zhapp/runtime.js` for the standard keep-alive and recovery behavior.
- TypeScript is **not** compiled or executed by `zhapp`. TypeScript is usable
  only as an authoring language if it is compiled ahead of time and the
  shipped result is ordinary browser JavaScript.
- Node.js modules, filesystem APIs, npm installation, and a server-side
  framework are not available at runtime. A framework or dependency must be
  bundled as browser-compatible JavaScript before shipping; the demo itself
  deliberately has no build step or external runtime assets.

The page must be launched through `zhapp.exe`, not opened as `file://`. The
shortest useful flow is:

1. Start `zhapp.exe examples\\api-demo.html` (or use
   `test-api-demo.bat` for the disposable manual fixture).
2. Include `<script src="/__zhapp/runtime.js"></script>` and read
   `zhapp_token` from `location.hash`; send it only as an `Authorization:
   Bearer TOKEN` header on authenticated requests.
3. Read the demo's request and response checks before selecting an endpoint:
   `/__zhapp/storage` is for app-owned state, pickers are for user-selected
   paths, and the direct filesystem routes are for explicitly authorized
   absolute Windows paths.

Do not use `localStorage` for application persistence. `zhapp` uses a random
HTTP port, so the browser origin changes between launches and local-storage
data is not a reliable application store. Use the authenticated
`GET`/`PUT /__zhapp/storage` API instead. It stores one opaque file beside the
application, is limited to 1 MiB, is whole-file last-writer-wins state, and
does not require the normal filesystem permission prompt. The server chooses
its path; the client never supplies one.

## Packaging

A `zhapp` page is one of two shapes:

- **Single HTML file** — `.html`, `.htm`, or `.happ`. The server serves that
  file directly; no archive is involved. A sidecar permissions manifest is
  optional (see "Permissions and mutation policy").
- **ZIP archive** — `.zhapp` or `.zip`. The archive contains the HTML
  entrypoint and its relative CSS, JavaScript, image, font, and data files.
  No manifest is required; a manifest is only used to declare startup
  permissions (see "Permissions and mutation policy").

The archive entrypoint is an `index.html` or `index.htm` member. When several
exist, the server serves the one closest to the archive root and treats its
directory as the site root, so `sub/index.html` becomes the site root and
relative references resolve from there. With no index member, a directory is
served as a generated listing (with a redirect to append a trailing slash).

Launch a page through the server, not `file://`:

```text
zhapp.exe examples\api-demo.html
zhapp.exe "C:\work\Lucent.zhapp"
```

Options: `--port N` (default is an ephemeral loopback port), `--no-browser`,
`--idle-timeout SECONDS`, `--ready-file PATH`, `--resume-token TOKEN`,
`--allow SPEC`, and `-- --app-arg VALUE...` for application arguments.

## Versioning and capabilities

This document describes the current native host build. There is no capability
or version negotiation endpoint; the only versioned surface is the runtime
script, which exposes `window.zhappRuntime.version` (currently `1`).

- Unknown HTTP headers are ignored.
- Unknown JSON fields with simple values (string, number, or boolean) are
  ignored; an unknown field whose value is an object or array fails request
  parsing with `400`.
- The `.permissions` manifest is strict: an unknown key makes the whole
  manifest invalid and prevents startup.
- Capability probing is explicit: send the field or header and branch on the
  resulting error code rather than assuming support.

## Scope and security model

- The server binds to loopback. The filesystem gateway rejects non-loopback
  peers.
- Requests are same-origin browser requests. Do not put bearer tokens or
  filesystem paths in URL paths or query strings.
- The launch URL carries a capability token in its fragment as
  `#zhapp_token=...`. A page sends it as `Authorization: Bearer TOKEN`.
- The token authenticates the browser client. It does **not** by itself grant
  filesystem access.
- Direct filesystem operations can require a separate native permission grant.
  A `.permissions` manifest may provide startup grants, or the native callback
  may ask the user at request time.
- `401` means the bearer token is missing or invalid. `403` with
  `permission_required` means authentication succeeded but filesystem access
  was not granted.
- The token stays in the URL fragment and request header. Do not copy it into
  application storage, a URL path, query parameters, logs, or API result text.

## Common request and error rules

### Paths

Filesystem paths must be absolute Windows paths: drive paths such as
`C:\\work\\file.txt`, UNC paths such as `\\\\server\\share\\file.txt`, or
extended absolute paths such as `\\\\?\\C:\\work\\file.txt`. Relative paths,
device paths, control characters, and unsafe reparse-point traversal are not
accepted. The demo normalizes `/` to `\\` before sending a path.

Paths are carried in one of three places:

1. JSON bodies for ordinary filesystem operations;
2. base64url-encoded UTF-8 headers for raw-byte writes;
3. native dialog hints, where the server still chooses the selected path.

### Errors

Error responses are JSON with this shape:

```json
{
  "error": {
    "code": "access_denied",
    "message": "Access to the file was denied."
  }
}
```

Important statuses include:

- `400` malformed JSON, invalid paths, unsupported modes, or unsafe reparse
  points;
- `401` missing or invalid bearer token;
- `403` missing filesystem permission or another forbidden operation;
- `404` missing file, directory, storage file, or route;
- `409` destination conflict, invalid selected type, cancelled dialog, or
  another filesystem conflict;
- `413` request, response, list, read, write, or storage limit;
- `416` a read offset past the end of the file;
- `501` a requested native dialog is unavailable.

Error codes worth branching on: `mtime_mismatch` (`412`) means a `replace`
write was refused because the file was newer than the caller's snapshot;
`not_found` (`404`) after a failed precondition means the file vanished, which
is a recreate decision rather than a conflict; `not_a_file` (`400`) means the
write target is a directory.

An agent should parse the error object for diagnostics, but must not retry a
mutation automatically merely because the response was interrupted. After a
write, save, move, copy, mkdir, recycle, or storage replacement has been
dispatched, an incomplete response does not prove that the operation failed.

## Endpoint map

| Endpoint | Method | Auth | Demonstrated in |
| --- | --- | --- | --- |
| `/__zhapp/runtime.js` | `GET` | no | Loaded by the demo page |
| `/__zhapp/ping` | `GET` | no | “Ping now” |
| `/__zhapp/restart-command` | `GET` | bearer token | “Fetch restart command” and runtime recovery |
| `/__zhapp/window?id=...` | `GET` | bearer token | — (called directly by apps; see below) |
| `/__zhapp/shutdown` | `POST` | bearer token | — (fallback; see below) |
| `/__zhapp/clipboard/v1/text` | `GET` / `PUT` | bearer token | “Read/Replace OS clipboard text” |
| `/__zhapp/fs/v1/list` | `POST` | bearer token | “List directory” |
| `/__zhapp/fs/v1/read` | `POST` | bearer token | “Read file” and “Stat file” |
| `/__zhapp/fs/v1/stats` | `POST` | bearer token | “Batch stats (one request)” |
| `/__zhapp/fs/v1/open` | `POST` | bearer token | “Open file…” |
| `/__zhapp/fs/v1/folder` | `POST` | bearer token | “Choose folder…” |
| `/__zhapp/fs/v1/write` | `PUT` | bearer token | “Confirm and write” |
| `/__zhapp/fs/v1/save` | `PUT` | bearer token | “Save bytes…” |
| `/__zhapp/fs/v1/mkdir` | `POST` | bearer token | “Confirm and mkdir” |
| `/__zhapp/fs/v1/move` | `POST` | bearer token | “Confirm and move” |
| `/__zhapp/fs/v1/copy` | `POST` | bearer token | “Confirm and copy” |
| `/__zhapp/fs/v1/recycle` | `POST` | bearer token | “Confirm and recycle” |
| `/__zhapp/fs/v1/drives` | `GET` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/host` | `GET` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/bin` | `GET` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/restore` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/empty-bin` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/delete` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/shell-open` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/reveal` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/verbs` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/shell-exec` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/fs/v1/process` | `POST` | bearer token | — (file-manager builds) |
| `/__zhapp/storage` | `GET` / `PUT` | bearer token | Application storage controls |

## Built-in lifecycle endpoints

### `GET /__zhapp/runtime.js`

This is a native built-in script, not an archive member. Include it with:

```html
<script src="/__zhapp/runtime.js"></script>
```

The runtime provides default keep-alive behavior, a visibility-resume ping,
lifecycle events, and delayed recovery UI after a connection failure. It calls
`/__zhapp/ping` and, when needed, `/__zhapp/restart-command` itself. It does
not guarantee that a frozen background browser page will execute timers.

The API demo deliberately uses the runtime instead of duplicating keep-alive
logic in its inline script.

#### Runtime events and lifecycle

The runtime dispatches `CustomEvent`s on `window` and also exposes
`zhappRuntime.on(name, callback)` / `zhappRuntime.off(name, callback)`.
Events and their `detail` payloads:

- `zhapp:runtime-start` / `zhapp:runtime-stop` — the runtime state snapshot.
- `zhapp:ping-start` — `{ attempt, reason, startedAt }`.
- `zhapp:ping-success` — `{ attempt, status, startedAt, finishedAt }`.
- `zhapp:ping-failure` — `{ attempt, error, startedAt, finishedAt }`.
- `zhapp:visibility` — `{ state }`.
- `zhapp:disconnect` — `{ error, attempt }`; cancelable, and preventing it
  suppresses the delayed recovery UI.
- `zhapp:reconnect` — the runtime state snapshot.
- `zhapp:restart-command` — `{ command }`.
- `zhapp:restart-command-failure` — `{ error }`.

There are no native lifecycle or shutdown events beyond these; applications
should also use standard browser events such as `visibilitychange` and
`beforeunload`. When the host stops (tray, idle timeout, closing the `--app`
browser window, or system shutdown) the page is not given a final opportunity
to save: pending work must be written before the server is closed. The
window-closed exit is best effort and needs nothing from the application:
zhapp matches its launched `--app` window by the index page's `<title>` and
otherwise relies on the idle timeout. Apps that want exact identification
instead of title sniffing can call `GET /__zhapp/window?id=...` (see below);
either way the exit is logged with reason `window-gone`.

Runtime recovery restores connectivity only. It detects a ping failure,
shows the reactivation command, and supports relaunching with a resume token;
it never saves or restores unsaved document content. Applications are
responsible for their own content durability through storage or filesystem
writes.

### `GET /__zhapp/ping`

This endpoint returns `200 OK` with an empty text body. It is the lightweight
keep-alive request and does not require the filesystem bearer token. A direct
diagnostic call is:

```js
const response = await fetch('/__zhapp/ping', {
  method: 'GET', mode: 'same-origin', credentials: 'omit',
  cache: 'no-store', redirect: 'error'
});
```

The response status, not a response body, is the useful result. The endpoint
does not grant filesystem access and does not return a token.

### `GET /__zhapp/restart-command`

This endpoint requires the bearer token and returns `text/plain` with
`Cache-Control: no-store`. The returned command contains the executable path,
content path, effective port and launch options, but not the bearer token. The
runtime combines the returned command with the token it already has when it
builds recovery UI.

```js
const response = await fetch('/__zhapp/restart-command', {
  method: 'GET', mode: 'same-origin', credentials: 'omit',
  cache: 'no-store', redirect: 'error',
  headers: { Authorization: 'Bearer ' + token }
});
const commandTemplate = await response.text();
```

The command is a recovery template. Do not execute it automatically from the
page. A recovery launch uses a resume-token mechanism so the same capability
can survive a process restart.

### `GET /__zhapp/window?id=...`

Exact identification of the application's own `--app` window. An app that
sets its own title — at load or anytime — can tell zhapp "my window's title
is currently this marker", and zhapp replies once it has found, or failed
to find, that window. The response arrives only after the lookup finishes
(about 1.5 seconds at most), so awaiting the fetch is the feedback signal;
the app then sets whatever title it likes. The built-in runtime never calls
this endpoint; the application owns the whole exchange in its own code:

```js
function randomMarker() {
  const alphabet = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-';
  const bytes = new Uint8Array(24);
  crypto.getRandomValues(bytes);
  return 'zhapp-' + Array.from(bytes, byte => alphabet[byte & 63]).join('');
}

const marker = randomMarker();
document.title = marker;
const response = await fetch('/__zhapp/window?id=' + marker, {
  method: 'GET', mode: 'same-origin', credentials: 'omit',
  cache: 'no-store', redirect: 'error',
  headers: { Authorization: 'Bearer ' + token }
});
const { matched } = await response.json();
document.title = 'My Application'; // any title the app wants
```

Rules: the marker must start with `zhapp-`, be 16 to 64 characters total,
and use only `[A-Za-z0-9_-]`; anything else is `400`. The bearer token
comes from the URL fragment exactly as for any other authenticated call,
and goes only in the `Authorization` header — the marker is a random
public handle, not a credential, so it is the one value allowed in the
query string. A missing or wrong token is `401`; any method other than
`GET` is `405`. Responses are JSON with `Cache-Control: no-store`:
`{"matched":true}` means the window was found and is now tracked;
`{"matched":false,"reason":"not-found"}` means the marker never appeared
in any matching window title in time; `{"matched":false,"reason":"disabled"}`
means window watching is not active for this session (tab presentation,
or a run that never armed the watch).

On `matched:false` the app should still set its own title and carry on:
the title-sniffing fallback keeps working for apps that never call this
endpoint. If the app changes the title while the request is in flight,
the match may fail; order the steps as above instead. The marker stays
visible in the window title for well under two seconds.

### `POST /__zhapp/shutdown`

Unconditional graceful shutdown. This is the fallback, not the expected
path: applications should register their windows above so closing the last
one ends the server on its own. Call this only when registration cannot
apply — tests, tools, and pages running where no window is watched. The
response is `200` with `{"shutdown":true}` and `Cache-Control: no-store`,
sent before the server exits; the shutdown is recorded in the adjacent
log with `reason=api-shutdown` and follows the same path as every other
clean exit (tray icon removed first, ready file deleted). A missing or
wrong bearer token is `401`; any method other than `POST` is `405`.

## Filesystem gateway

All gateway routes are below `/__zhapp/fs/v1/`, require the bearer token, and
use the same loopback listener. Direct file operations are subject to the
application's filesystem permission grant and the current Windows ACL/UAC
rules.

### `POST /__zhapp/fs/v1/list`

List matching entries under an absolute directory. The body is JSON:

```json
{
  "directory": "C:\\work",
  "glob": "**/*.json",
  "recursive": true,
  "includeDirectories": false,
  "includeReparsePoints": false
}
```

Parameters:

- `directory` is required and must be absolute;
- `glob` is optional; when omitted, the server uses `*` for a non-recursive
  search and `**` for a recursive search. `*` matches immediate names and
  `**/` can cross directory levels;
- `recursive` controls traversal into child directories;
- `includeDirectories` controls whether directory records are emitted and
  defaults to `false` at the native endpoint (the demo sends `true` explicitly);
- `includeReparsePoints` controls whether reparse-point entries are included.
  The safe default is `false`; recursive traversal does not follow them when
  they are excluded.

The response is newline-delimited JSON, not a JSON array. The stream is the
signaling channel: the HTTP status only says whether the request was
accepted. Everything decided before the walk starts keeps a real HTTP
status in the existing error envelope (wrong method, bad token, bad body
or glob, `permission_required`, the 429 backstop, and a missing or
non-directory root). Once accepted, the server sends `200` with
`application/x-ndjson` immediately and no `Content-Length` (`Connection:
close` ends the body), then one line per match as found.

Each ordinary record has this shape:

```json
{
  "path": "C:\\work\\data.json",
  "name": "data.json",
  "kind": "file",
  "size": 123,
  "mtimeUtc": "2026-10-24T12:34:56.789Z",
  "mtime": 1792845296789,
  "ctime": 1792845200000,
  "atime": 1792845296000,
  "attributes": 32,
  "readonly": false,
  "hidden": false,
  "system": false,
  "reparse": false
}
```

`ctime`/`atime` are creation/last-access milliseconds since the Unix epoch,
`attributes` is the raw `DWORD` file-attribute bitmask, and the four booleans
decode the common bits. All come from the same `FindFirstFileW` record that
already supplied `size`/`mtime`, so there is no extra per-file cost. Directory
records report `size: 0` (not a recursive total) with the same time/attribute
fields. Reparse points report `reparse: true` and are never followed.

Every stream ends with exactly one terminal record:

```json
{"type":"end","count":1}
```

The count must equal the number of ordinary records, and a `200` no longer
means success — only the end record does. A client should reject a listing
that has no end record, has data after the end record, or has a count that
does not match. Two more record types can appear:

- `{"type":"warning","code":"access_denied","path":"...","message":"..."}`
  means one folder was skipped and the walk carried on; the stream still
  ends with a normal end record, so the results are complete except for the
  named folders. Warning lines do not count toward the end record's count.
  A lock conflict skips the same way but keeps its own code,
  `sharing_violation` ("in use by another program"), and is retryable; it
  is never reported as `access_denied`. The same split applies to status
  errors derived from filesystem calls (`409` + `sharing_violation` for
  locks, `403` + `access_denied` for denials).
- `{"type":"error","code":"...","message":"..."}` means the walk aborted
  after the headers went out; it is the last line and no end record
  follows. A stream with no terminal record at all (dropped connection)
  means unknown and should be shown as partial.

There are no result caps: no entry limit, no byte limit, no queue limit.
The client's Stop button aborts the fetch, which stops the walk; a folder
that changes mid-listing may show small inconsistencies, which a refresh
corrects. Reparse points stay omitted by default; requesting them with
recursion can revisit directories through junctions, so abort with Stop.

The demo exposes all five list parameters, with safe defaults, so an agent can
see exactly which options were sent rather than inferring them from a hidden
helper.

### `POST /__zhapp/fs/v1/read`

Read raw file bytes. The body is JSON:

```json
{
  "path": "C:\\work\\large.bin",
  "offset": 1024,
  "length": 4096
}
```

`path` is required. `offset` defaults to `0` and is a byte offset. `length` is
optional; if omitted, the server reads from the offset to EOF. If supplied, it
is an upper bound, so a request reaching EOF may return fewer bytes. An offset
past EOF is an error. The normal per-request read limit is 64 MiB.

The response is `application/octet-stream` with these metadata headers:

- `Content-Length`: bytes actually returned in the body;
- `X-Zhapp-Size`: total file size, regardless of the requested range;
- `X-Zhapp-Mtime`: modification time in milliseconds since the Unix epoch, truncated toward the past;
- `X-Zhapp-Path`: base64url UTF-8 path metadata.

The body length must be checked against the expected returned range. Do not
confuse `X-Zhapp-Size` with the body length.

#### Stat-like metadata read

There is no separate stat endpoint. To obtain metadata without transferring
file contents, use the same read route with an explicit zero length:

```json
{
  "path": "C:\\work\\large.bin",
  "offset": 0,
  "length": 0
}
```

The response body must be empty. `X-Zhapp-Size`, `X-Zhapp-Mtime`, and
`X-Zhapp-Path` still describe the file. The API demo has a separate stat
control so this important pattern is not hidden inside the ordinary read.

#### `POST /__zhapp/fs/v1/stats`

Batch metadata for arbitrary paths in one round-trip — the file-manager
primitive that avoids N+1 per-file stats. The body is JSON:

```json
{
  "paths": ["C:\\work\\a.txt", "C:\\work\\missing.txt"]
}
```

`paths` is required, non-empty, and capped at 1024 entries. The response is
NDJSON with the `list` record shape plus owner/access fields (see below),
in input order, followed by the mandatory `{"type":"end","count":N}` record.
A bad path does not fail the batch; it yields a per-entry error record
instead:

```json
{"path":"C:\\work\\a.txt","name":"a.txt","kind":"file","size":123,"mtime":1792845296789,"ctime":1792845200000,"atime":1792845296000,"attributes":32,"readonly":false,"hidden":false,"system":false,"reparse":false}
{"path":"C:\\work\\missing.txt","error":{"code":"not_found","message":"The file was not found.","status":404}}
{"type":"end","count":2}
```

Each path requires `PermissionRead`. Directory entries report `size: 0`.
Reparse points are reported, never followed. The API demo's “Batch stats”
control exercises this route. Stats is deliberately unchanged by list
streaming: it stays buffered with per-entry error records and its
1024-path cap, for re-checking known paths after a mutation.

Success records (only) also carry owner identity and your access verdict.
The new fields, shown trimmed (the full record keeps every field above):

```json
{"path":"C:\\work\\a.txt","owner":"S-1-5-21-1403139121-18189713-2495187386-1005","ownerName":"TURKEY\\CodexSandboxOnline","access":{"read":true,"write":false,"delete":false},"locked":false}
```

`owner` is the owner SID string and `ownerName` the resolved `domain\name`,
null when the SID does not resolve (the SID is still kept). `owner: null`
means the owner could not be read at all — every file has an owner, so null
is signal, not missing data. The access booleans answer "can I do this right
now", measured empirically: the host attempts to open the object the way each
operation would (read, write, delete on the item itself), and any failure —
denied, locked, gone mid-batch — reads `false`. Locks reading `false` is
deliberate. The verdict is moment-in-time; `delete` predicts the delete right,
not full recycle success (bin availability and shell cancel live outside it),
and deletion granted solely through the parent folder reads `false`. `locked` is true when any of the record's opens hit a sharing or lock
violation — the "close the program" versus "no permission" split for
messaging. Beyond that the booleans never say *why*. Error records and
`list` output are unchanged — no owner/access/locked enrichment there.

### `POST /__zhapp/fs/v1/open`

Open a native file picker, then read the file selected by the user. The body is
JSON and the fields are optional advisory hints:

```json
{
  "directory": "C:\\work",
  "name": "notes.md",
  "filter": "Markdown and text (*.md;*.txt)\u0000*.md;*.txt\u0000Markdown (*.md)\u0000*.md\u0000Text (*.txt)\u0000*.txt"
}
```

`directory` is an initial-directory hint. `name` is a suggested filename.
Neither field is the final destination or a promise that the dialog will open
that path. `filter` is an optional UTF-8 string containing NUL-separated
display-label/pattern pairs. In JSON, encode each NUL as `\u0000`; for
example, the request above offers Markdown and text, Markdown, and Text.
The host appends `All files (*.*)` as the final fallback option and initially
selects the first supplied filter (index 1, as required by Win32). An empty
filter uses only the host's All files option. Filter labels and patterns may
not contain control characters, and the current host accepts at most 64 pairs
and 16 KiB of encoded filter data.

The native callback returns the actual selected absolute path, and the
response uses the same raw-byte body and metadata headers as `read`.

Dialog cancellation returns a conflict-style error with code
`dialog_cancelled`. The route is authenticated before a native dialog is
requested.

### `POST /__zhapp/fs/v1/folder`

Open a native folder picker. The optional JSON body is:

```json
{
  "directory": "C:\\work"
}
```

The directory is an initial hint only. A successful response is JSON:

```json
{
  "operation": "folder",
  "path": "C:\\work\\selected"
}
```

The returned path is the actual user selection. A selected file, invalid path,
or reparse-point folder is rejected. Cancellation is not a successful empty
selection.

### `PUT /__zhapp/fs/v1/write`

Write raw bytes to a client-specified absolute path. The body is
`application/octet-stream`; it is not JSON. The path is carried in a base64url
UTF-8 header so it never appears in the URL:

```text
PUT /__zhapp/fs/v1/write
Authorization: Bearer TOKEN
Content-Type: application/octet-stream
X-Zhapp-Path: <base64url UTF-8 absolute path>
X-Zhapp-Write-Mode: replace

raw bytes
```

`X-Zhapp-Write-Mode` is `replace` or `append`:

- `replace` writes a temporary file and atomically replaces the destination;
- `append` opens or creates the destination and appends the body.

A `replace` write may carry an optional `X-Zhapp-Mtime` request header: the
modification time in milliseconds since the Unix epoch (truncated toward the
past) that the client last observed for this path — normally the
`X-Zhapp-Mtime` response header from a preceding `read`, or the `mtime` field
of the preceding write response. The server applies the write only if the
file's current mtime is not newer than the supplied value. Otherwise it
responds `412 Precondition Failed` with code `mtime_mismatch` and a fresh
`X-Zhapp-Mtime` header, so a client that knows the conflicting change was its
own prior write can retry without re-reading. If the file no longer exists
the server responds `404`, not `412`, because recreation and conflict
resolution are different decisions. `append` writes ignore the header, and
host-driven `save` and storage writes discard any client-supplied value.

The comparison is `current <= sent`, so the header is a *stale-work guard*, not
a lock: a caller that sends a far-future value disables the check for that
write. That is acceptable because the gateway is loopback-only and the token
holder could already write unconditionally; it is not a defence against a
malicious client.

The demo exposes both modes explicitly. The body may be empty. `Content-Length`
is required and chunked transfer is not supported. Supply a fixed-size body
such as a `Uint8Array`, `ArrayBuffer`, or `Blob`; the browser supplies
`Content-Length`, so do not attempt to set that header from JavaScript. The
normal write limit is 64 MiB. A successful response is:

```json
{
  "bytesWritten": 10,
  "size": 10,
  "mtime": 1792845296789
}
```

The client must not automatically retry a write after dispatch if the response
is lost or malformed: the bytes may already have reached disk.

### `PUT /__zhapp/fs/v1/save`

Save raw bytes through a native save-file dialog. The request body is raw
`application/octet-stream` bytes. Optional advisory dialog hints are carried
as base64url UTF-8 headers:

```text
X-Zhapp-Dialog-Directory: <base64url UTF-8 absolute directory>
X-Zhapp-Dialog-Name: <base64url UTF-8 filename>
X-Zhapp-Dialog-Filter: <base64url UTF-8 NUL-separated label/pattern pairs>
```

The dialog selects the actual destination. The route then performs an atomic
replacement at that selected path. A successful response is:

```json
{
  "operation": "save",
  "path": "C:\\work\\saved.txt",
  "bytesWritten": 10,
  "size": 10,
  "mtime": 1792845296789
}
```

The directory, name, and filter headers are hints, not client-controlled
destinations. The filter header uses the same NUL-separated label/pattern
format as the open JSON field, but the complete UTF-8 byte string is encoded
as base64url so the NULs never appear in an HTTP header. Save also appends the
host's `All files (*.*)` fallback and initially selects filter index 1. There
is no separate default-extension parameter: the current host does not append
`.md` (or any other extension) when the user enters a filename without one.
Save has the normal 64 MiB write limit, requires `Content-Length`, and does
not support chunked transfer. Native dialog cancellation is a normal error
result.

Filters are supported by the current native host. Unsupported or malformed
filter data is rejected with `400` (`invalid_request` for open and
`invalid_dialog_hint` for save); unknown unrelated JSON fields remain ignored
for compatibility. No newer host version is required beyond the current
native build.

### `POST /__zhapp/fs/v1/mkdir`

Create exactly one directory:

```json
{
  "path": "C:\\work\\new-folder"
}
```

The parent directory must already exist. An existing destination returns a
conflict; this operation does not create an entire missing parent chain. The
success response is:

```json
{
  "operation": "mkdir",
  "path": "C:\\work\\new-folder"
}
```

### `POST /__zhapp/fs/v1/move`

Move either a file or a directory:

```json
{
  "source": "C:\\work\\old.txt",
  "destination": "C:\\work\\new.txt",
  "overwrite": false
}
```

`overwrite` defaults to `false` and existing destinations return `409` unless
it is explicitly `true`. Move requires write permission for both source and
destination, must remain on one volume, and cannot move an item into itself.
Directory moves use the native move primitive and preserve the directory tree.

Successful responses include resulting metadata:

```json
{
  "operation": "move",
  "source": "C:\\work\\old.txt",
  "destination": "C:\\work\\new.txt",
  "metadata": {
    "size": 10,
    "mtime": 1792845296789
  }
}
```

The demo exposes `overwrite` as an explicit checkbox and still requires a
second confirmation before dispatch.

### `POST /__zhapp/fs/v1/copy`

Copy a file or directory:

```json
{
  "source": "C:\\work\\old.txt",
  "destination": "D:\\backup\\old.txt",
  "overwrite": false
}
```

Copy requires read permission for the source and write permission for the
destination. `overwrite` defaults to `false`. File copies use the native
file copy operation. Directory copies never delete existing destination
content as part of the copy, and an existing directory merges only when
overwrite is explicit.

The response is newline-delimited JSON, like `list`: the HTTP status only
says whether the request was accepted, and only the end record means
success. There are no depth or entry caps; the walk is iterative and
reparse points are never followed. A reparse point anywhere in the source
tree — including the source itself — is skipped with a warning and is not
recreated at the destination. Per-entry failures (unreadable files, access
denied, conflicts, overlong paths) become warning records and never abort
the copy. A dropped connection means partial.

```json
{"type":"progress","entries":1200,"bytes":456789}
{"type":"warning","code":"reparse_point_skipped","path":"C:\\work\\link","message":"Reparse points are not copied."}
{"type":"end","operation":"copy","source":"C:\\work","destination":"D:\\backup","entries":1201,"skipped":1,"bytes":456789}
```

`progress` records are periodic (`entries`/`bytes` so far) and carry no
per-entry detail. Each `warning` names one skipped entry. The terminal
`end` record carries `operation`, `source`, `destination`, and exact
counts: `entries` counts every file and directory copied **including the
root** (a single-file copy reports `entries: 1`); `skipped` counts every
entry not copied and always equals the number of warnings; `bytes` counts
file content bytes actually copied. A `{type:error}` record instead of
`end` means the walk aborted (for example, the destination volume went
away); a client abort leaves a partial destination with no cleanup.

### `POST /__zhapp/fs/v1/recycle`

Send one or more files or directories to the Windows Recycle Bin in one
call. There is no single-item form: a lone item is a batch of one. The body
carries `paths`, a non-empty array of absolute paths (at most 256; more is
`413` code `recycle_limit`):

```json
{
  "paths": ["C:\\work\\old.txt", "C:\\work\\older.txt"]
}
```

The old `source` and `path` bodies, and an empty or missing `paths`, are
`400` code `invalid_request`. So are duplicate paths (compared
case-insensitively) and a path nested inside another path of the same batch.

The implementation uses Windows undo-enabled recycle semantics. It does not
permanently delete files, and there is deliberately no `/delete` endpoint.
The demo requires an explicit confirmation because this is the destructive
filesystem operation.

Validation is all-or-nothing and runs before any shell work, per item in
request order: absolute path, write permission, existence, reparse points,
and a usable Recycle Bin. The first failing item fails the whole request
with the status and error code that item alone would have produced, its
message prefixed with the index (for example `paths[2]: ...`). Nothing is
touched in that case. Volumes with no Recycle Bin (network shares, many
removable drives, SUBST letters) refuse with `409` code `no_recycle_bin`
instead of silently becoming a permanent delete.

Once validation passes the response is `200` whenever the shell ran, with
one result per path in request order and the host's whole-call time in
milliseconds:

```json
{
  "operation": "recycle",
  "hostMs": 1120,
  "results": [
    {
      "source": "C:\\work\\old.txt",
      "id": "C:\\$Recycle.Bin\\S-1-5-21-...\\$RABCD12.txt"
    },
    {
      "source": "C:\\work\\older.txt",
      "error": {
        "code": "not_recycled",
        "message": "...",
        "hresult": 2147942405
      }
    }
  ]
}
```

In file-manager builds a successful result carries the bin item's `id`. It
lasts until the item leaves the bin and is what restore takes. Plain builds
recycle the items one at a time and return no ids. A failed item carries an
`error` object instead of an `id`; `hresult` is the raw shell HRESULT as an
unsigned decimal number when there is one:

- `recycle_cancelled`: the shell stopped the item (user cancel, elevation
  refusal under the silent flags).
- `not_recycled`: the item is gone but the shell never confirmed it reached
  the bin, so it may have been permanently deleted.
- `shell_error`: any other shell failure for that item.

One item failing does not stop the others. If the whole shell operation
fails, every item reports that failure.

In file-manager builds the batch is a single shell operation, so it is much
faster than one call per item.

## File-manager routes (`ZHAPP_FILE_MANAGER` builds only)

The routes below exist only in builds compiled with
`ZHAPP_FILE_MANAGER=1`. Base builds answer `404` on all of them. Every
route declares the capability it needs (see "Permissions and mutation
policy"); a `403 permission_required` error names the missing one in both
its message and a `capability` field.

### `GET /__zhapp/fs/v1/drives`

List every volume with no request body. The response is a JSON array:

```json
[
  {
    "path": "C:\\",
    "type": "fixed",
    "label": "System",
    "filesystem": "NTFS",
    "free": 123456789,
    "total": 987654321,
    "serial": 12345678,
    "isSystem": true
  },
  {
    "path": "D:\\",
    "type": "cdrom",
    "label": null,
    "filesystem": null,
    "free": null,
    "total": null,
    "serial": null,
    "isSystem": false
  }
]
```

`type` is one of `fixed`, `removable`, `remote`, `cdrom`, `ramdisk`,
`unknown`, or `no_root`. `free`/`total` are bytes, `serial` is the volume
serial number, and `isSystem` marks the volume Windows boots from. Label,
filesystem, serial, and capacity are queried for fixed, RAM, and removable
volumes only (removable runs with critical-error dialogs suppressed);
remote, optical, and unknown volumes report nulls, because those calls can
block for many seconds on a dead share or an empty drive. Capacity UI must
stay null-safe. There is no drive filtering: grants are machine-wide in
this build. Requires the read capability.

### `GET /__zhapp/fs/v1/host`

Host facts with no request body: process directories, the temp folder, the
profile known folders, and the process identity. The response is a JSON
object:

```json
{
  "cwd": "C:\\work",
  "exeDir": "C:\\tools",
  "temp": "C:\\Users\\alan\\AppData\\Local\\Temp",
  "profileDir": "C:\\Users\\alan",
  "desktopDir": "C:\\Users\\alan\\Desktop",
  "documentsDir": "C:\\Users\\alan\\Documents",
  "downloadsDir": "C:\\Users\\alan\\Downloads",
  "musicDir": "C:\\Users\\alan\\Music",
  "picturesDir": "C:\\Users\\alan\\Pictures",
  "videosDir": "C:\\Users\\alan\\Videos",
  "user": "TURKEY\\alan",
  "userSid": "S-1-5-21-1403139121-18189713-2495187386-1006",
  "isAdmin": false,
  "elevated": false,
  "integrity": "medium"
}
```

`cwd` is the server process's current working directory; `exeDir` is the
folder containing the running executable. Both are absolute plain-form
paths. The working directory can drift, so a client locating its own
installation should use `exeDir`. `temp` is the server process's temp
folder, absolute plain form without a trailing backslash; it is the
client's bootstrap writable path for one-shot exec probes whose only
output is a temp-file round-trip. `profileDir`, `desktopDir`,
`documentsDir`, `downloadsDir`, `musicDir`, `picturesDir`, and
`videosDir` are the process user's profile known folders
(`FOLDERID_Profile`, `FOLDERID_Desktop`, `FOLDERID_Documents`,
`FOLDERID_Downloads`, `FOLDERID_Music`, `FOLDERID_Pictures`, and
`FOLDERID_Videos`), resolved host-side so a client never guesses
profile paths (relocated profiles, OneDrive redirects). Each is an
absolute plain-form path without a trailing backslash (a drive root
keeps its own), or `null` when that folder cannot be resolved on the
host — never an empty string and never a guessed path. A null field
means the client keeps its own fallback for that folder. `user` is the process user's
`domain\name` and `userSid` its SID string; comparing `userSid` to a stat
record's `owner` answers "me or somebody else" exactly, since names can
collide across domains. `elevated` is whether this token is elevated now;
`isAdmin` is whether the user holds admin rights at all, including
split-token UAC admins — the three-way split (standard, split-token
admin, elevated) drives honest take-ownership UX, interpreted client-side.
`integrity` is the token integrity level (`untrusted`, `low`, `medium`,
`medium-plus`, `high`, `system`, `protected`, or `unknown`). Bearer token
only; no filesystem capability is required. Fetch once per session.

### `GET /__zhapp/fs/v1/bin`

List the Recycle Bin with no request body. The response is NDJSON with one
record per item plus the mandatory `{"type":"end","count":N}` record:

```json
{
  "id": "C:\\$Recycle.Bin\\S-1-5-21-...\\$RABCD12.txt",
  "name": "old.txt",
  "path": "C:\\work\\old.txt",
  "kind": "file",
  "size": 123,
  "mtime": 1792845296789,
  "deleted": 1792845300000
}
```

`id` is the bin identity (an `$R` path, opaque beyond that), `path` is the
original location (null when its metadata is unreadable), `size`/`mtime`
describe the original file, and `deleted` is the deletion time in
milliseconds (null when unknown). Requires the read capability.

### `POST /__zhapp/fs/v1/restore`

Restore one or more bin items through the shell, so the bin's own metadata
stays consistent. There is no single-item form: a lone item is a batch of
one. The body carries `paths`, a non-empty array of bin item ids (at most
256; more is `413` code `restore_limit`):

```json
{
  "paths": [
    "C:\\$Recycle.Bin\\S-1-5-21-...\\$RABCD12.txt",
    "C:\\$Recycle.Bin\\S-1-5-21-...\\$REFGH34.txt"
  ]
}
```

The old `id` and `path` bodies, and an empty or missing `paths`, are `400`
code `invalid_request`. So are a relative id and a duplicate id (compared
case-insensitively); the message carries the index (for example
`paths[1]: ...`) and nothing is restored. Requires the write capability.

Once the request is accepted the response is `200` whenever the shell ran,
with one result per id in request order and the host's whole-call time in
milliseconds:

```json
{
  "operation": "restore",
  "hostMs": 640,
  "results": [
    {
      "id": "C:\\$Recycle.Bin\\S-1-5-21-...\\$RABCD12.txt",
      "path": "C:\\work\\old.txt"
    },
    {
      "id": "C:\\$Recycle.Bin\\S-1-5-21-...\\$REFGH34.txt",
      "error": {
        "code": "restore_collision",
        "message": "The original name is occupied; restore needs the destination to be free."
      }
    }
  ]
}
```

A failed item carries an `error` object instead of a `path`, and one item
failing does not stop the others:

- `restore_collision`: the original name is occupied, or another id in the
  same batch restores to the same name. Nothing is overwritten.
- `restore_parent_missing`: the original parent folder is gone. It is not
  recreated.
- `not_found`: the id is no longer in the bin, or is not a bin item.
- `shell_error`: any other shell failure; `hresult` is the raw shell HRESULT
  as an unsigned decimal number. If the shell verb itself fails, every item
  that reached it reports that failure.

The checks for the first three run before any shell verb, so no dialog is
raised and a failing item is left in the bin untouched. The remaining items
go to the shell in a single call, which is much faster than one call per
item.


### `POST /__zhapp/fs/v1/empty-bin`

Empty the Recycle Bin on all volumes. The body must be valid JSON (`{}`):

```json
{
  "operation": "empty-bin"
}
```

This acts on global shared state and cannot be undone. Requires the write
capability.

### `POST /__zhapp/fs/v1/delete`

Permanently delete a file or directory. A distinct route, never reachable
by accident; the client should use it only for Shift+Delete and bin
emptying semantics:

```json
{
  "source": "C:\\work\\old.txt"
}
```

Files delete directly. A non-empty directory needs an explicit recursive
flag and fails with `409` code `directory_not_empty` without it:

```json
{
  "source": "C:\\work\\old-folder",
  "recursive": true
}
```

The response streams newline-delimited JSON with the same terminal
contract as `copy`: periodic `progress` records, one warning per skipped
entry, and exactly one `end` record with exact `entries`/`skipped`/`bytes`
counts (`entries` includes the root). There is no depth cap; deletion is
iterative and post-order (children before their directory). A reparse
point is never removed or followed: it warns with code
`reparse_point_skipped` and counts as skipped, and each ancestor directory
left non-empty then warns `not_empty` on its own removal failure, so the
stream says exactly what survived and why. Read-only files and directories
have the flag cleared and are deleted. A successful single-file delete
ends with:

```json
{"type":"end","operation":"delete","source":"C:\\work\\old.txt","entries":1,"skipped":0,"bytes":123}
```

A `{type:error}` record instead of `end` means the walk aborted; a client
abort leaves a partially deleted tree with no cleanup.

Requires the write capability.

### `POST /__zhapp/fs/v1/shell-open`

Open a path with the shell on the STA worker thread:

```json
{
  "path": "C:\\work\\notes.txt",
  "verb": "edit"
}
```

`path` must be absolute. An omitted `verb` means the default verb — what a
double-click does — not the string `"open"`, since some types lack it or
have a different default. An explicit verb is 1–64 characters of letters,
digits, `_`, `-`, or `.`; useful values include `edit`, `print`, `runas`,
`openas` (Open With dialog), `explore`, and `properties`. Use the verbs
route to discover what a path offers. A successful response carries the
process id when the shell reports one:

```json
{
  "operation": "open-with-shell",
  "path": "C:\\work\\notes.txt",
  "pid": 1234
}
```

Requires the exec capability.

### `POST /__zhapp/fs/v1/reveal`

Reveal a path in Explorer (`explorer /select,`):

```json
{
  "path": "C:\\work\\notes.txt"
}
```

The path must exist and must not contain a quote character. A successful
response is `{"operation":"reveal","path":"..."}`. Requires the exec
capability.

### `POST /__zhapp/fs/v1/verbs`

List the verbs the shell offers for a path — what Explorer builds its
context menu from:

```json
{
  "path": "C:\\work\\notes.txt"
}
```

The response is a JSON array of `{"verb":...,"label":...}` pairs. Entries
with an empty `verb` are label-only and cannot be invoked by name.
Requires the exec capability.

### `POST /__zhapp/fs/v1/shell-exec`

Full `ShellExecuteEx`: paths, URLs, parameters, working directory, and
show state, honoring file associations, App Paths, URLs, and elevation:

```json
{
  "path": "C:\\work\\app.exe",
  "verb": "runas",
  "parameters": "--serve --port 8080",
  "directory": "C:\\work",
  "show": "show"
}
```

Only `path` is required: an absolute path or a URL with a
two-or-more-letter scheme (at most 8192 characters). `verb` follows the
shell-open rules. `parameters` passes through verbatim (at most 32767
characters). `directory`, when present, must be absolute. `show` is one of
`show`, `hide`, `minimize`, or `maximize`. The response matches shell-open
with operation `shell-exec`. Requires the exec capability.

With `"verb": "runas"`, elevation runs per-action behind UAC while zhapp
itself stays standard. A declined consent prompt fails the request with
`500 shell_error` and `shellCode` 1223 (`ERROR_CANCELLED`), so decline
reads as user-cancelled; this shape is derived from the implementation and
still wants one live human confirmation. Return timing is launch-only with
no completion signal: the request blocks until the shell call returns
(including through the consent prompt) and carries a `pid` when the shell
reports one, so the client verifies effects by re-probing. UAC-off,
Server-SKU, and credential-prompt behaviors are shell-owned and pass
through unclassified like any shell result.

### `POST /__zhapp/fs/v1/process`

`CreateProcess` with a command line, optional working directory and
environment:

```json
{
  "commandLine": "\"C:\\work\\tool.exe\" --verify input.dat",
  "directory": "C:\\work",
  "environment": {"TOOL_MODE": "strict"},
  "wait": true
}
```

Only `commandLine` is required (non-empty, at most 32767 characters,
passed verbatim with no shell). Consoles never flash: processes always
start with `CREATE_NO_WINDOW`. `environment` is a string-to-string map of
at most 512 entries with non-empty `=`-free names and no duplicates; it is
merged over the inherited environment. `wait`, when true, blocks the
request until the child exits and adds its exit code:

```json
{
  "operation": "process",
  "pid": 1234,
  "exitCode": 0
}
```

Without `wait` there is no `exitCode`. Requires the exec capability.

### Shell failure pass-through

Shell failures are not classified: every one returns `500` with the raw
value bubbled up and a generic message:

```json
{
  "error": {
    "code": "shell_error",
    "message": "The shell operation failed.",
    "shellCode": 2
  }
}
```

`ShellExecuteEx` failures carry `shellCode` (the `SE_ERR_*` value);
HRESULT failures carry `hresult`. Only the missing-target shape is
verified live. Note that newer Windows may route unknown URL schemes to a
store lookup and report success instead of failing.

## Application storage

Application storage is separate from the general filesystem gateway. It is one
small opaque file owned by the application. The server chooses the path beside
the launched content file or archive; the client never supplies it.
### Storage identity and lifetime

The storage filename is the content stem plus `.storage`, beside the content:

- `C:\work\Lucent.html` → `C:\work\Lucent.storage`
- `C:\work\Lucent.zhapp` → `C:\work\Lucent.storage`

Switching between `Lucent.html` and `Lucent.zhapp` in the same folder
therefore shares one storage file. Renaming or moving the app changes the
storage path, which starts as a fresh empty store; the host does not migrate
content for the client. Applications should treat storage as state tied to
the current content location and keep durable records in user-selected
filesystem paths when they must survive renaming or moving.

### Cross-launch coordination

Separate launches of the same content can read and write the same storage
file, and each launch has a different loopback port and therefore a different
browser origin. The host provides no coordination between launches:
`PUT /__zhapp/storage` is whole-file last-writer-wins, and client-supplied
precondition headers are ignored for storage. Browser mechanisms such as Web
Locks and `BroadcastChannel` do not coordinate across different origins, so a
same-origin lock is not complete protection across launches. If concurrent
windows may update storage, coordinate through the storage contents
themselves or accept last-writer-wins semantics.

### `GET /__zhapp/storage`

Requires the bearer token but does not require a normal filesystem permission
prompt. It returns the complete storage file as raw bytes. If no storage file
exists yet, it returns `404` with `storage_unavailable`.

The response uses the same byte metadata headers as a file read, including
`X-Zhapp-Size` and `X-Zhapp-Mtime`, but the application should treat the
body as its own opaque format.

### `PUT /__zhapp/storage`

Replace the complete storage file atomically:

```text
PUT /__zhapp/storage
Authorization: Bearer TOKEN
Content-Type: application/octet-stream
Content-Length: 25

{"theme":"dark","count":1}
```

The maximum body is 1 MiB. `Content-Length` is required. Supply a fixed-size
body such as a `Uint8Array`, `ArrayBuffer`, or `Blob`; the browser supplies
`Content-Length`, so do not attempt to set that header from JavaScript. The
server ignores
client-supplied `X-Zhapp-Path`, `X-Zhapp-Write-Mode`, and `X-Zhapp-Mtime`
headers and always
chooses the application storage path and replacement mode. A successful
response is the normal write result:

```json
{
  "bytesWritten": 25,
  "size": 25,
  "mtime": 1792845296789
}
```

Storage is whole-file, last-writer-wins state. Two windows of the same
application should coordinate if they may update it concurrently. As with
other writes, an interrupted response is ambiguous and must not trigger an
automatic retry.

The API demo's storage controls intentionally show both the no-path GET and
the full-file replacement PUT.

## OS clipboard text

Programmatic `CF_UNICODETEXT` access in both directions, without a browser
focus or gesture requirement -- the desktop-application behavior the browser
clipboard API cannot provide to a background page. Requires the bearer token;
deliberately requires no filesystem permission prompt.

```text
GET /__zhapp/clipboard/v1/text
Authorization: Bearer TOKEN

PUT /__zhapp/clipboard/v1/text
Authorization: Bearer TOKEN
Content-Type: text/plain; charset=utf-8
Content-Length: 10

hello_clip
```

`GET` returns `200 text/plain; charset=utf-8` with the raw UTF-8 clipboard
text. It returns `404 clipboard_empty` when the clipboard holds no
`CF_UNICODETEXT`, and `409 clipboard_busy` when another application is
holding the clipboard open. `PUT` replaces the clipboard text atomically via
`EmptyClipboard` + `SetClipboardData` and returns
`{"bytesWritten":N}` with the UTF-8 byte count. `PUT` requires
`Content-Length`, rejects chunked transfer, returns `400 invalid_utf8` for
malformed UTF-8, and uses the same 64 MiB body limit as file writes
(`413 body_limit`). There is no image support: `CF_DIB`/`CF_BITMAP` are out
of scope. The API demo's clipboard section exercises both directions.

## Permissions and mutation policy

The application permission manifest is beside the HTML entrypoint. For a
single HTML file (`Lucent.html`), it is a sidecar file with the same stem:

```text
C:\work\Lucent.permissions
```

For an archive, it is a member beside the entrypoint index: an archive whose
index is `index.html` uses an `index.permissions` member, and an archive whose
index is `sub/index.html` uses `sub/index.permissions`.

A base-build manifest requires `read`, `write`, and `scope`:

```text
read=true
write=true
scope=content_folder
```

File-manager builds add an `exec` key and an `all_drives` scope value, and
each capability key becomes optional as long as at least one is present —
`read` is implied by either of the others, so a manifest naming only
`write` or only `exec` is fine:

```text
exec=true
scope=all_drives
```

The three independent capabilities are:

- `read` — list, read, stats, drives, bin listing. Prompted as "read
  files".
- `write` — write, mkdir, move, copy, recycle, restore, empty-bin,
  permanent delete. Prompted as "change and delete files".
- `exec` — shell-open, reveal, verbs, shell-exec, process. Prompted as
  "run programs". (File-manager builds only.)

There is no ladder and no ordering beyond the read implication. `scope`
stays a separate key:

- `content_folder` — the folder containing the content, or the parent folder
  of a single HTML file. This is a folder-scoped grant covering that folder
  and its descendants.
- `all_fixed_local_drives` — local fixed volumes only; it does not include UNC
  shares or removable media. Old grants keep this meaning in both builds.
- `all_drives` — every volume, including removable and network.
  (File-manager builds only.)

A manifest cannot declare an arbitrary folder path. Arbitrary folders can
only be granted interactively through the native permission dialog. An
optional `window` key sets the launch window: `maximized`, `fullscreen`,
`explicit`, or `WIDTHxHEIGHT`.

A capability is approved three ways, and the timing differs. A launch flag
approves it with no prompt at all. A manifest declaration makes the app ask
up front: one startup prompt lists every declared capability and startup
waits for the answer. Anything else is prompted for at the first attempt
to use it, which doubles as a mistake guard: a client that wrongly calls a
mutation route surfaces a visible approval prompt instead of silently
succeeding. The launch flag `--allow SPEC` states the run's complete
capability policy without prompting: SPEC is three slots for read, write,
and exec, each the letter or `-`, so `--allow r-x` permits reads and
program launches while `--allow ---` refuses everything. The spec is
exact with no implication, so name every capability the run needs. It
intersects already-persisted grants, the manifest's access bits are not
consulted, and denied capabilities refuse without prompting, so headless
runs never hang. In base builds no route requires exec, so the `x` slot
grants nothing there.

Permission grants are remembered for the application and user, and can be
cleared with the tray "Revoke file permissions" command. Flag approvals
persist like clicked ones, storing the capability set, so a later run
prompts only for newly requested capabilities. File-manager builds keep
separate grant files from base builds. Selecting a file in
the Open or Save dialog does **not** create a lasting grant: it authorizes
only that single read or write, and later access to the same path follows the
normal permission flow. Native picker, storage, clipboard, and host routes
need no capability: the dialog is the consent for pickers, and storage,
clipboard, and host are bearer-only. Every other route declares the capability it needs, and a
`403 permission_required` error names the missing one in both its message
and a `capability` field (file-manager builds).

The gateway rejects unsafe reparse-point traversal. Listings omit reparse
points by default. Copy and delete never follow reparse points: one met
during the walk is skipped with a warning, while a reparse point above the
source or destination (operating through a junction) is still refused
up front.

The browser demo's confirmation dialogs are an application-level safeguard.
They are separate from the native filesystem permission grant and from Windows
ACL/UAC enforcement.

Confirmation requirements come in layers. A client should distinguish:

- **Native permission checks** — the first access to a path or scope prompts
  once; once granted, ordinary writes do not prompt again.
- **Explicit user commands** such as Save — the application may confirm each
  explicit command in its own UI.
- **User-authorized recurring operations** such as backup autosave — the
  application should record the user's one-time authorization and then write
  without a fresh prompt on every write.
- **Destructive or conflicting operations** — recycle, overwrite, or writes
  that cross the current grant should add an extra application-level
  confirmation.

## Currently unsupported

The current native host does not support:

- **Default save extensions** — Save never appends `.md` (or any extension)
  when the user enters a filename without one.
- **Chunked transfer** — writes and saves require `Content-Length`.
- **Permanent deletion in base builds** — there is no `/delete` endpoint
  and recycle is the destructive filesystem operation. File-manager builds
  add `POST /__zhapp/fs/v1/delete` (for Shift+Delete and bin-emptying
  semantics only) alongside bin restore and emptying.
- **A capability or version endpoint** — probe support by request and error
  code (see "Versioning and capabilities").
- **Native lifecycle events** — applications use the runtime events and
  standard browser events.
- **Host coordination across launches** — storage is last-writer-wins and is
  not protected by any host-provided lock.

File-type filters **are** supported by `open` and `save`; only the default
extension is unsupported.

## Demo-to-contract checklist

Use `examples/api-demo.html` as a quick smoke test in this order:

1. Load the page through `zhapp.exe examples\\api-demo.html` so the
   token is present.
2. Use **Ping now** to check the listener without filesystem authentication.
3. Use **List directory** with the visible glob and recursion fields; inspect
   the NDJSON end record and any warning records for skipped folders.
4. Use **Read file** for full bytes and **Stat file** for metadata with no body.
5. Use **Open file**, **Choose folder**, and **Save bytes** to exercise native
   dialog selection and advisory hints.
6. Use **Load** and **Replace application storage** to exercise the permission-
   free application-owned storage file.
7. Use write, mkdir, move/copy, and recycle only against disposable test data;
   the demo's UI asks for confirmation before each mutation, and destructive
   operations add an extra confirmation.
8. Use **Read OS clipboard text** and **Replace OS clipboard text** to
   exercise bearer-authenticated background clipboard access without focus.
9. Use **Fetch restart command** to verify authenticated recovery metadata. The
   result is a command template; do not execute it from the page.

The page is intentionally text-first. The explanatory labels and this file are
part of the API surface: an agent should be able to understand the request
shape and safety implications without reading the native implementation.
