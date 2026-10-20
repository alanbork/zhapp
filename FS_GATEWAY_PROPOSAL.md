# zhapp filesystem gateway proposal

## Summary

Add a localhost-only HTTP filesystem gateway to `zhapp`, with filesystem
authorization controlled by a native persistent permission dialog rather than
by a command-line switch.
It should use ordinary independent HTTP requests rather than a side-channel
WebSocket or one multiplexed RPC. Each request owns its filesystem handles and
can run on a different worker, so concurrent reads, writes, and directory
searches do not contend on a shared RPC connection.

The gateway should not put a native operating-system path directly in the URL.
Paths should be carried as UTF-8 JSON for metadata operations, or as a
URL-safe base64 value in a header when the request body is a raw file stream.
This avoids URL escaping, slash, `#`, `?`, percent-decoding, Unicode, and URL
length ambiguities while keeping the API straightforward.

The gateway uses a per-process, cryptographically random bearer token to
authenticate the intended same-origin client. The token alone does not grant
filesystem access; a matching persistent application permission is also
required. The intended
threat model is an uninvited web origin, not a hostile same-user process. A
same-user process can generally inspect or interfere with a desktop process at
the same privilege level, so making the token impossible for that process to
obtain is not the goal here. The token exists to keep arbitrary websites from
using the gateway merely because they can guess or discover its port.

Use at least 128 bits of entropy; 256 bits is preferable and still easy to
handle as a 43-character base64url string.

## Scope and startup behavior

The gateway is prepared automatically for the launched application. Preparing
the loopback endpoint grants no filesystem access by itself. If the entrypoint
has a same-stem `.permissions` manifest, zhapp validates it and obtains the
declared grant before launching the browser; otherwise the first real
filesystem operation must match a persisted permission grant or synchronously
open the native permission dialog. The old `--fs-gateway` switch is accepted
as a compatibility no-op.

The server's browser-launch URL becomes something like
`http://127.0.0.1:PORT/#zhapp_token=TOKEN`. A token-file option can remain
available for non-browser clients, but it is not part of the normal flow.

Recommended defaults:

* Bind only to `127.0.0.1`; optionally bind `::1` as a separate, explicit
  choice. Never bind all interfaces by default.
* Generate a fresh capability token on every process start with
  `BCryptGenRandom` (or the strongest equivalent available on the supported
  Windows versions).
* Convey the capability token to the intended website in the launch URL's
  **fragment**: `http://127.0.0.1:PORT/#zhapp_token=TOKEN`. The fragment is
  available to the page's JavaScript but is not sent in the HTTP request or
  normal `Referer` header.
* The website reads the capability token from the fragment and sends it as
  `Authorization: Bearer TOKEN` on filesystem API requests. Keeping the
  fragment is intentional: a normal browser reload preserves it, so no
  session exchange or browser storage is needed.
* Do not accept the token in an API query string or filesystem path. A token in
  a query would be needlessly exposed to URL logs, history, screenshots, and
  referral mechanisms.
* A token file is unnecessary for the normal website flow. It may be provided
  as an optional developer/testing feature, but the tray UI should not print
  the token to a normal log.
* Continue to enforce the Windows account's normal ACLs. “Arbitrary file”
  means any path the `zhapp` process can access, not bypassing the operating
  system's permissions.
* ZIP/`.zhapp` identities use a versioned fast CRC manifest of normalized
  member names, file/directory kinds, uncompressed sizes, and entry CRC-32s.
  The manifest is fingerprinted from central-directory data without
  decompressing archive payloads. Bare HTML identities use the canonical exact
  HTML path. A grant contains read and/or write access plus either the
  requested folder and descendants or all local fixed drives.
  Entrypoint permission manifests are named beside the gateway HTML as
  `<entrypoint-stem>.permissions`, whether the gateway is an archive member or
  a bare HTML file. They may declare `read`, `write`, and either
  `content_folder` or `all_fixed_local_drives`; their exact bytes and presence
  are included in the application identity.
* Require absolute paths by default. Support UTF-8 conversion to Windows
  wide paths, UNC paths, and `\\?\` extended paths. Never use the process
  current directory as implicit state.

### Reload and recovery

A normal browser reload is expected and must not require the user to relaunch
the archive. The capability remains in the URL fragment, which the browser
preserves across reloads. The page reads it again and sends it in the
`Authorization` header. No `sessionStorage`, `localStorage`, cookie, or
session-exchange endpoint is required.

The fragment is not a private vault: any JavaScript running in the same origin
can read it. That is acceptable only if the loaded zhapp application and its
scripts are trusted. It must not be described as protection against a
malicious archive, an XSS bug, or a compromised same-origin dependency. The
same-origin rule is the relevant boundary, not the storage mechanism.

If zhapp must load untrusted web content while keeping filesystem access
available to a trusted controller, the correct hardening is origin isolation:
serve the trusted controller and the filesystem gateway on a separate origin,
load untrusted content in a sandboxed frame, and expose only a narrowly
validated `postMessage` protocol from the trusted controller. That is a
separate, more complex product mode.

For a safer deployment, add `--fs-root PATH` as an optional policy. In root
mode, canonicalize the requested path and require it to remain below the root.
The unrestricted mode requested here can remain available, but it should
produce a prominent warning because it is intentionally equivalent to giving
the caller desktop-level file access.

## Fixed endpoint surface

Use a fixed API prefix that cannot be confused with an archive member:

```text
/__zhapp/fs/v1/
```

The fixed first-version surface includes file reads/writes/listing plus
explicit filesystem mutations. It intentionally has no permanent-delete
operation:

### Read a file

```http
POST /__zhapp/fs/v1/read HTTP/1.1
Authorization: Bearer TOKEN
Content-Type: application/json

{"path":"C:\\work\\notes.txt","offset":0,"length":65536}
```

`offset` is optional and defaults to zero. Omitting `length` means “read to
end”; when supplied it is an upper bound, so a read stops at EOF even when
fewer bytes remain (including zero for an empty file). Requests above the
configured read limit still return `413`. This prevents accidental unbounded
responses. The
response is the raw file bytes with `Content-Type: application/octet-stream`,
`Content-Length`, and these metadata headers:

```text
X-Zhapp-Path: <base64url UTF-8 path>
X-Zhapp-Size: 12345
X-Zhapp-Mtime-Us: 1792170000000000
```

The metadata is advisory for the particular open/read operation. Clients that
need a stable snapshot should use a returned file identity or an application
level compare-and-write policy.

`HEAD /__zhapp/fs/v1/read` is not recommended because a request body on HEAD
is poorly supported by clients. The directory operation below is the normal
metadata query.

### Replace or write a file

Use a raw request body so large files are not base64-encoded:

```http
PUT /__zhapp/fs/v1/write HTTP/1.1
Authorization: Bearer TOKEN
Content-Type: application/octet-stream
X-Zhapp-Path: Qzpcd29ya1xub3Rlcy50eHQ
X-Zhapp-Write-Mode: replace
Content-Length: 11

hello world
```

`X-Zhapp-Path` is base64url of the UTF-8 path. The example is illustrative;
the implementation should emit the unpadded base64url form and the client
must not hand-assemble it. The SDK/helper should expose `write(path, bytes)`
so callers rarely see the encoding.

Write modes:

* `replace` (default): write a sibling temporary file, flush it, and atomically
  replace the destination with `MoveFileExW`. This prevents a reader from
  seeing a half-written replacement.
* `append`: open the destination with append semantics.
* `offset`: require `X-Zhapp-Offset` and write that byte range in place.

The first release can implement `replace` and `append`; `offset` is useful for
resumable transfers but is not required for the basic gateway. A successful
write returns JSON containing bytes written, final size, and modification time.

### Find files and return metadata in the same response

```http
POST /__zhapp/fs/v1/list HTTP/1.1
Authorization: Bearer TOKEN
Content-Type: application/json

{"directory":"C:\\work","glob":"**/*.cpp","recursive":true}
```

The glob is matched against the path relative to `directory`; it is not a
regular expression. Support `*`, `?`, and `**`. On Windows matching should be
case-insensitive in the same spirit as normal Windows file lookup. A plain
`*.cpp` searches the immediate directory; `**/*.cpp` searches recursively.

Every returned file record must contain its metadata; there is no follow-up
stat call:

```json
{"path":"C:/work/src/main.cpp","name":"main.cpp","kind":"file",
 "size":18432,"mtimeUtc":"2026-10-16T18:05:12.345Z",
 "mtimeUnixMs":1792173912345}
```

Always return `application/x-ndjson` and emit one record per line, followed by:

```json
{"type":"end","count":1234}
```

The enumeration and stat should be performed from the same directory handle
where the platform permits it. The values describe what was observed; files
can still change immediately afterward, as with any filesystem listing. By
default return regular files only. An explicit `includeDirectories` option
can include directories, and an explicit `includeReparsePoints` option can
include symlinks/junctions rather than silently following them.

### File management mutations

The photo-organizer demo also needs authenticated, independent mutations. Keep
the source and destination in JSON rather than putting paths in the route:

```http
POST /__zhapp/fs/v1/mkdir
{"path":"C:\\photos\\new-album"}
```

`mkdir` creates one directory at the requested absolute path. A caller that
needs several levels should create each missing parent explicitly; this keeps
the operation's success and failure boundaries unambiguous.

```http
POST /__zhapp/fs/v1/move
{"source":"C:\\photos\\old.jpg","destination":"C:\\photos\\new.jpg","overwrite":false}

POST /__zhapp/fs/v1/copy
{"source":"C:\\photos\\old.jpg","destination":"D:\\backup\\old.jpg","overwrite":false}

POST /__zhapp/fs/v1/recycle
{"source":"C:\\photos\\old.jpg"}
```

`move` is the rename primitive when source and destination share a parent
directory. `MoveFileExW` handles both files and directories, so the same
primitive supports rename and cross-directory move for either kind. `copy`
preserves the source. `CopyFileW` is file-only; directory copy must therefore
use explicit recursive or Windows Shell semantics, with a documented policy
for nested failures, reparse points, overwrite, and rollback. The current
implementation uses bounded recursion, rejects source/self or source-descendant
destinations, does not follow reparse points, and does not delete existing
destination content. Cross-volume moves are rejected rather than implemented
as copy-plus-delete. `recycle` uses
`SHFileOperationW` with `FOF_ALLOWUNDO`; that Shell recycle operation handles
both files and directories. It sends the source to the Windows Recycle Bin and
does not permanently delete it. There is no `/__zhapp/fs/v1/delete` route.
These operations should return the normalized operation, source/destination,
and resulting metadata when a destination remains available. Directory move,
copy, and recycle must be covered independently from file mutations.

## Path representation

Do not use a route such as `/file/C:\work\a#b.txt`. It creates avoidable
ambiguities around separators, reserved URL characters, normalization, and
Unicode. The protocol has two deliberately boring rules:

1. JSON paths are UTF-8 strings and are decoded exactly once. Reject embedded
   NULs, control characters, malformed UTF-8, relative paths (unless a future
   scoped-root mode explicitly permits them), and paths that exceed the
   supported Windows length.
2. A raw streaming write uses `X-Zhapp-Path`, containing base64url of the
   UTF-8 path. The header is ASCII and therefore has no path escaping problem.

The server must never concatenate a URL path with a filesystem path, invoke a
shell, or change the process current directory. In unrestricted mode it can
open the normalized absolute path directly; in root mode it must check the
canonical path before opening and again avoid following an escape through a
reparse point.

## Concurrency model

The current server already accepts connections and dispatches request work to
workers. Preserve that model, with these gateway rules:

* One HTTP request has one request context and its own Windows file handles.
* No global filesystem mutex, shared seek position, shared current directory,
  or shared “active RPC” slot.
* Read and write streams use bounded buffers and send/receive incrementally;
  never load an entire file into a process-wide buffer.
* Use a bounded worker pool or a bounded concurrent-request limit so an
  untrusted local client cannot create unlimited threads. The limit is a
  guardrail, not a serialization point; different requests proceed in
  parallel up to the limit.
* Use `FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE` where
  compatible with the requested operation, so independent clients do not
  deadlock merely because one has a file open.
* Default to one request per connection with `Connection: close`. This keeps
  the implementation simple and avoids making persistent HTTP connections a
  hidden queue. Persistent connections can be added later without changing
  the operation contract.
* Enforce request-body, response, timeout, and per-operation limits. Return
  `413 Payload Too Large` or `429 Too Many Requests` instead of allowing
  memory or thread exhaustion.

This gives the desired CGI-like property—each operation is an independent
invocation—without the contention and lifecycle complexity of a second
WebSocket RPC channel.

## Authentication and security details

### Threat model

The security boundary is the browser origin plus the persisted application
permission. A page that was not launched with the gateway token and a matching
grant must not be able to read or write files merely because it can send
traffic to `127.0.0.1`. The design is not intended to
defend against a process already running with equivalent user privileges;
such a process can usually inspect the command line, process memory, local
files, or the loopback connection directly.

Origin checks and bearer tokens protect against other browser origins. They do
not distinguish trusted JavaScript from malicious JavaScript running under the
same origin; the browser deliberately gives those scripts the same authority.

The token is a short-lived client-authentication capability; the persisted
permission record is the authorization database:

* Generate 16 random bytes (128 bits) for the capability token and encode it
  with base64url. This is compact enough for a launch fragment while making
  guessing infeasible.
* Compare the decoded token in constant time.
* Require the capability token on `read`, `write`, and `list`, including error
  paths that might otherwise reveal whether a path exists.
* Never enable permissive CORS. In particular, do not return
  `Access-Control-Allow-Origin: *`, and do not allow arbitrary origins to send
  credentials. The intended app is same-origin with the gateway's archive
  page, and its JavaScript can send the bearer header directly.
* Reject unauthenticated requests before touching the requested filesystem
  path. A hostile website may still cause a harmless `401` response, but it
  must not be able to use the browser as an authenticated filesystem client.
* Rate-limit failed authentication and close the connection after a small
  number of failures. This is defense in depth, not a substitute for enough
  entropy.
* Bind to loopback and reject non-loopback peers. The token is still required
  because any local process can connect to a loopback port.
* Put the capability token only in the launch URL fragment, never in a query,
  archive listing, HTTP `Referer`, crash dump, or normal request log. Redact
  `Authorization` and `X-Zhapp-Path` if request logging is added. The fragment
  is chosen specifically because browsers do not send it to the server.
* Keep a visible tray action to revoke all saved file permissions. Stopping the
  process revokes the per-process token and invalidates all prior clients.
* The API is prepared for ordinary archive serving, but no filesystem operation
  is authorized until the native permission policy allows it.

A 32-bit token is the only part of the simple design that deserves caution. It
has about 4.3 billion possible values. A hostile website cannot read the
token, but it may be able to send many blind requests to loopback, so a
successful guess must be infeasible rather than merely inconvenient. The
proposal therefore standardizes on a 128-bit random token, with rate limiting
as defense in depth. The token is revoked when the server stops; filesystem
grants are separately revoked through the tray action.

## Errors

Return a small stable JSON error envelope for API errors:

```json
{"error":{"code":"not_found","message":"The file was not found."}}
```

Suggested status mapping:

* `400` malformed JSON, invalid path, invalid glob, or unsupported option
* `401` missing or invalid token
* `403` Windows access denied or root-policy rejection
* `404` file or directory not found
* `409` write conflict or atomic replacement failure
* `413` request exceeds configured size
* `429` concurrency/rate limit reached
* `500` unexpected server error

Do not include secrets in errors. The path may be returned only when the
caller is already authenticated and the application benefits from it; otherwise
return a generic message to reduce local information leakage.

## Suggested implementation order

1. Add the opt-in listener, startup token generation, loopback check, and
   authorization middleware.
2. Add `read` with bounded streaming and `write` with atomic `replace`.
3. Add `list` with glob matching and size/mtime in every record; emit the
   single NDJSON result format.
4. Add the token-file ACL/UI handoff and tray token regeneration.
5. Add offline socket tests for concurrent reads/writes, Unicode and reserved
   characters in paths, long paths, glob results, metadata fields, invalid
   tokens, traversal/root policy, large bodies, and atomic-write behavior.

This keeps the first implementation small: fixed HTTP routes, one directory
result format, no WebSocket, no RPC multiplexer, no path-in-URL grammar, and no
extra stat endpoint.
