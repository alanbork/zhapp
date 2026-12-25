# zhapp server

`zhapp` is a small Windows tool for running trusted HTML applications locally
with a double-click — a lightweight cousin of Neutralino and an ultra-lightweight
alternative to Electron. Point it at a `.zhapp`/`.zip` archive, a single
`.html` file, or nothing at all (which opens a launcher), and it starts a
loopback-only server, opens the app in your browser or a native app window, and
gives that app — and any agent driving it — controlled, permission-gated access
to the local filesystem, clipboard, and application storage. Because everything
stays on `127.0.0.1`, there is nothing to install and nothing to deploy: copy
`zhapp.exe` and your HTML file to any Windows machine and run it. It is native
Win32 code built from the source in this directory (WDK 7.1
`sources`/`makefile` format, legacy MSVCRT setting, C++03-compatible), and this
document is its full specification — what it serves, how it launches, what its
HTTP gateway exposes, and how to build and test it.

**Why zhapp instead of Electron or Neutralino?** The short answer is overhead.
Electron ships a complete Chromium and Node.js runtime, so a trivial "open a
window and read a file" app weighs hundreds of megabytes and takes seconds to
start. zhapp is a single native executable of roughly 200 KB — about the size
of one medium image — that drives whatever Chromium browser is already installed
on the machine. You can get remarkably close to the Electron feel without
bundling anything extra: zhapp launches the page in Edge or Chrome through the
browser's own `--app` option, which opens a chromeless desktop window with your
icon and title. When you want more control over the window, zhapp can instead
hand off to `tabless.exe`, its own ~50 KB WebView2 host that ships beside
`zhapp.exe`. There is no installer, no bundled browser runtime, and nothing to
update independently of your application.

Despite being tiny, zhapp gives applications the OS surface that a normal
desktop file-handling program expects: reading and writing files (with the
gateway's permission dialog standing in for usual OS consent), creating
directories, moving and copying with progress, the Windows Recycle Bin for safe
deletion, native open/save/folder-picker dialogs, clipboard text, and a small
per-application storage file. Applications declare their intended filesystem
access up front in a `.permissions` manifest, the user approves it through a
native Windows dialog, and grants persist per application identity — so a zhapp
app behaves like a real desktop program, not a webpage.

The design deliberately avoids the classic pitfalls of browser-based local
apps. Because zhapp serves on a random loopback port and hands the page a
bearer token in the launch fragment, an internet webpage cannot reach your
application or its gateway. And because the browser's `localStorage` does not
survive zhapp's random ports, zhapp provides its own application storage: a
per-app file that persists across launches and never requires granting full
filesystem access. In exchange for that simplicity, zhapp makes trade-offs an
adopter should understand up front: no bundled browser engine (so rendering
depends on the installed Edge or Chrome), no Node.js main process (logic lives
in the page), and a Windows-native host with a cross-platform lane for
development only, not deployment.

The current implementation:

- Opens a `.zhapp` or `.zip` archive from the command line.
- Opens a single `.happ`, `.html`, or `.htm` file from the command line and serves that
  file at `/`; directory/folder serving is not enabled for single-file mode.
- Opens the launcher configuration screen when no content is supplied; the
  screen can choose content and presentation defaults before launching.
- Binds only to `127.0.0.1`.
- Declares itself high-DPI aware and embeds a multi-resolution blue `Z` icon
  in the executable and tray icon. The icon is checked in as `zhapp.ico`.
- Uses a worker thread per HTTP connection.
- Enables a same-origin filesystem gateway with no extra command-line switch;
  its 128-bit capability token is carried in the launch URL fragment.
- Shows a native Windows permission dialog on the first filesystem operation.
  Read and modify access are separate choices (file-manager builds add a
  third: running programs). The default scope is the requested folder and its
  descendants; the dialog can grant all local fixed drives, or all drives in
  file-manager builds. The prompt is dispatched to the tray window's UI thread
  so its modal message loop and foreground activation are owned by the same
  thread; if Windows still denies foreground activation, the taskbar button
  flashes.
  Grants persist per user for the application identity. For development loops,
  the `--allow SPEC` launch option states the run's capability policy with
  no prompts (for example `--allow rwx`), and those approvals persist like
  clicked ones.
- Serves `GET` and `HEAD` requests.
- Detects the shallowest directory containing `index.html` or `index.htm`.
- Supports stored and Deflate ZIP entries through the pinned miniz v1.14
  dependency in `vendor/`.
- Treats member names and URL paths as UTF-8.
- Provides directory listings when a directory has no index file.
- Creates a tray icon with `(re)Open app in browser`, `Copy URL`,
  `Show Info...`, `Revoke file permissions` (when the gateway is enabled),
  `Keep alive`, `Stop server`, and `Exit` commands.
- Opens the tray menu from primary/single activation as well as context-menu
  activation, so mouse, keyboard, and touchscreen users can reach every tray
  command. Double activation still opens the browser directly.
- Expires after 60 minutes of active computer time without a request by default;
  sleep and hibernation do not consume the idle budget. After Windows reports
  a resume, expiration is held off for an additional 15 minutes so the browser
  and other applications have time to recover.
- Exits shortly after the browser window is closed when it launched an `--app`
  window itself. This is best effort: zhapp recognizes its own Edge,
  Chrome, or tabless app window by the `<title>` of the index page, with
  nothing for the application to opt into, and polls that window once a
  second. If the title is missing or the window is not recognized
  (including browser-tab and default-browser presentation), nothing
  changes and the idle timeout above still applies. The tray Keep alive
  setting is honored, and the exit is logged as `window-gone`.
  An application that sets its own title can instead identify its window
  exactly with the authenticated `GET /__zhapp/window?id=...` route (see
  [`API onboarding.md`](API%20onboarding.md)); the window-gone exit and
  Keep alive behavior are the same either way.
- Exposes `GET /__zhapp/ping` for same-origin browser keep-alive requests. The
  launch fragment includes the configured idle timeout so a cooperating page
  can ping at half that interval while it remains open.
- Serves the built-in same-origin lifecycle client at
  `GET /__zhapp/runtime.js`. An application can include
  `<script src="/__zhapp/runtime.js"></script>` to get the default half-timeout
  keep-alive, visibility-resume ping, lifecycle events, and in-memory restart
  command caching without duplicating that code. After a keep-alive failure it
  emits a cancelable `zhapp:disconnect` event and, unless the event is
  canceled, displays an isolated recovery panel after a short delay. The
  panel contains a copy button and the cached restart command, but it makes no
  assumptions about the page's DOM structure or CSS. An application that
  supplies its own recovery UI can call `event.preventDefault()` from the
  browser event listener or `detail.preventDefault()` from `runtime.on()`.
  The runtime does not guarantee execution while a browser has frozen a page;
  it makes the supported behavior consistent and exposes failures to the
  application.
- Exposes an authenticated plain-text `GET /__zhapp/restart-command` endpoint.
  It returns a copyable restart command without the bearer token; the app can
  append the token it already read from the launch fragment. A recovery launch
  uses `--resume-token TOKEN` to preserve the same capability across a process
  restart.
- Exposes authenticated `GET`/`PUT /__zhapp/clipboard/v1/text` for reading and
  replacing the OS clipboard text from a background page, with no filesystem
  permission prompt (bearer token only, like host metadata).
- Exposes an authenticated `POST /__zhapp/shutdown` fallback that shuts the
  server down cleanly; see [`API onboarding.md`](API%20onboarding.md).
- Appends lifecycle records to `zhapp-shutdown.log` beside `zhapp.exe`. A clean
  run has a `STARTED` record followed by a `SHUTDOWN` record containing the
  local port, bearer token, timestamp, and shutdown reason. If the newest
  `STARTED` record has no following `SHUTDOWN` record, the previous process did
  not complete its normal shutdown path (for example, a crash, forced kill, or
  power loss). The log contains the bearer token and should be treated as
  sensitive local diagnostic data.

## Repository notes

- `breaking-changes.md` is the running checklist of host-API changes that can
  break an existing consumer; check it before porting a client.
- `recycle-restore-investigation.md` consolidates the recycle/restore
  investigation history and open questions (original handoff filenames are
  kept in its section headers so citations from source comments resolve).
- `clean.bat` stages regenerable intermediates (logs, build output,
  bytecode caches, session backups) under `stagedTrash\` by moving, never
  deleting. Executables are never staged.

## Example applications

The `examples\` folder contains three standalone HTML applications that
exercise the server and gateway; each is a single self-contained HTML file
with no framework, network assets, or build step. Detailed walkthroughs for
each demo live in [`examples/README.md`](examples/README.md).

- **File gateway demo** (`examples\file-browser.html`) — a minimal file
  browser: enter an absolute Windows directory path and list, navigate, and
  view its files through the authenticated gateway. Run:
  `zhapp.exe examples\file-browser.html`
- **Minimal API demo** (`examples\api-demo.html`) — an intentionally small,
  annotated smoke-test client covering every local API (lifecycle, storage,
  clipboard, pickers, filesystem mutations). Each control documents its
  request shape and returned metadata so an agent can copy the pattern
  without reading source code. Run:
  `zhapp.exe examples\api-demo.html`
- **Photo organizer demo** (`examples\photo-organizer.html`) — a file-management
  demo with image thumbnails, renaming, moving, copying, and undo-enabled
  Recycle Bin deletes, with explicit confirmation for every destructive
  action. Run: `zhapp.exe examples\photo-organizer.html`

`test-api-demo.bat` starts the API demo with a generated temporary fixture
directory for a manual check of the native permission dialog; see
[`examples/README.md`](examples/README.md).

The complete agent-facing HTTP contract is documented in
[`API onboarding.md`](API%20onboarding.md); the demos are its executable
smoke-test clients. The gateway also exposes authenticated JSON mutation
endpoints:

```text
POST /__zhapp/fs/v1/mkdir
{"path":"C:\\photos\\new-album"}

POST /__zhapp/fs/v1/move
{"source":"C:\\photos\\old.jpg","destination":"C:\\photos\\new.jpg","overwrite":false}

POST /__zhapp/fs/v1/copy
{"source":"C:\\photos\\old.jpg","destination":"D:\\backup\\old.jpg","overwrite":false}

POST /__zhapp/fs/v1/recycle
{"paths":["C:\\photos\\old.jpg","C:\\photos\\older.jpg"]}
```

`mkdir` creates one directory at the requested absolute path; the parent must
already exist. Move handles both files and directories: `MoveFileExW` is the
native rename/move primitive for either kind, and is also the rename operation
when the destination remains in the same directory. Existing destinations
return `409` unless `overwrite:true` is supplied. Cross-volume moves are
rejected rather than silently turning into copy-plus-delete. `copy` streams
NDJSON like `list`: progress records while it walks, warning records for
skipped reparse-point entries and per-entry failures (which never abort the
copy), and one final end record with exact `entries`/`skipped`/`bytes`
counts, so a `200` alone no longer means success for copy either. Recycle
takes one or more paths (from a single file up to 256) in one request, handles
both files and directories, and puts them in the Windows Recycle Bin — it
**never permanently deletes them**. The response is
`{"operation":"recycle","hostMs":N,"results":[...]}`, one result per path in
request order, each either `{"source":...,"id":...}` or
`{"source":...,"error":{...}}`; the request is validated in full before
anything is recycled, so a rejected request changes nothing. There is
deliberately no `/__zhapp/fs/v1/delete` route in base builds; file-manager
builds (`ZHAPP_FILE_MANAGER=1`) add it with an explicit recursive flag,
alongside Recycle Bin listing, restore, and emptying, drive discovery, and
shell launch routes — see [`API onboarding.md`](API%20onboarding.md) for the
contracts. Successful move responses include the operation, source,
destination, and resulting size/modification metadata; copy ends with the
NDJSON end record described above instead.

### Permission identity

An application may declare startup filesystem access in a simple UTF-8
`<entrypoint-stem>.permissions` manifest. For example, an archive whose actual
gateway is `site/index.html` contains `site/index.permissions`; a bare
`C:\Apps\demo.html` application uses `C:\Apps\demo.permissions`. The manifest
belongs to the launch entrypoint and is not changed by later HTML navigation.

The format is deliberately small and does not contain host paths:

```text
read=true
write=true
scope=content_folder
```

`scope` is either `content_folder` (the folder containing the launched ZIP or
HTML file and its descendants) or `all_fixed_local_drives`. A present manifest
is validated before the browser opens; if its requested access has not already
been approved for this application identity, zhapp shows the native approval
dialog during startup. A malformed manifest fails closed. Without a manifest,
the existing request-time permission flow remains available. If startup consent
is denied, zhapp still opens the application, but filesystem requests remain
denied until the normal request-time permission flow grants access.
The exact manifest bytes, including whether the file is present, participate in
the application identity, so changing the declaration requires fresh consent.

ZIP and `.zhapp` applications use a fast versioned CRC manifest assembled from
the ZIP central directory. It records each normalized member name, file or
directory type, uncompressed size, and associated CRC-32. No archive payload is
decompressed or rescanned to create the identity. The manifest is compactly
fingerprinted and stored permissions therefore follow the same application
when its archive is moved or renamed. A changed member normally changes its
CRC and requires consent again. This is a durable application fingerprint, not
a cryptographic authenticity signature.

Bare HTML applications use the canonical exact HTML path as their identity, so
replacing the file at that path retains its grant while moving it to another
path does not. Permission records are stored per user under `%LOCALAPPDATA%`;
they contain grants, not gateway tokens.

Write/modify permission covers replacing, appending, moving, copying, creating
directories, and sending items to the Windows Recycle Bin. Recycle remains the
only destructive filesystem primitive in base builds and still requires the
demo's explicit confirmation; file-manager builds add a separate
permanent-delete route plus bin restore and emptying under the same write
capability. Windows ACLs and UAC
continue to apply; a zhapp grant does not elevate the process.

## Launcher configuration

Running `zhapp.exe` without a content argument opens the launcher configuration
screen. Before showing that screen, a renamed executable automatically looks
beside it for matching content: `NAME.zhapp` first, then `NAME.happ` (a raw
HTML application). If neither file exists, it opens the configuration screen;
it does not open the old file picker automatically. The screen provides
browser choices (Automatic, Edge, Chrome, System default, or Tabless),
windowing mode (Desktop window or Browser window), and window size (Manual
size, Maximized, or Full screen). **Desktop window** is the default
presentation and uses the selected Chromium browser's `--app` mode.
The **Open file...** button opens the
existing content picker; **Save defaults** persists the current global defaults
without requiring an application to be opened. **Close** dismisses the screen
without opening content. **Register .zhapp/.happ...** offers to register both
file types for the current user so they can be opened by double-clicking them.

The selected browser, presentation, and window defaults are saved in one global
per-user settings file below `%LOCALAPPDATA%\zhapp`. There is no recently-used
list and no per-application settings store in the launcher; an application's
own data lives in its `.storage` file (see below).

The command line accepts the same settings for a direct launch:

```text
zhapp.exe CONTENT [--browser automatic|edge|chrome|default|tabless]
                 [--presentation app|browser]
                 [--window explicit|maximized|fullscreen|WIDTHxHEIGHT]
                 [--window-size WIDTHxHEIGHT]
```

`--browser BROWSER` selects the browser command. Automatic prefers Edge, then
Chrome. `--presentation app` opens a Chromium application window without normal
browser chrome; `--presentation browser` opens a normal browser window or tab.
Application presentation requires Edge, Chrome, or tabless. `--browser tabless`
launches the WebView2 host `tabless.exe`, which must sit beside `zhapp.exe`
(it is never searched for elsewhere and Automatic never picks it); tabless
always runs in application presentation, whatever `--presentation` says.
`--window explicit` uses the saved explicit size, while `--window WIDTHxHEIGHT`
or `--window-size WIDTHxHEIGHT` sets the explicit size for that invocation.
`--window maximized` and `--window fullscreen` request those browser window
states. The existing server options,
including `--no-browser`, `--port`, `--ready-file`, `--idle-timeout`,
`--resume-token`, and `--allow SPEC`, remain available.

An application can receive ordered arguments through the initial URL fragment.
Use the standard `--` option terminator after the content path; every argument
after it is forwarded unchanged as a repeated `zhapp_arg` value:

```text
zhapp.exe markdownEditor.zhapp -- agents.md
zhapp.exe markdownEditor.zhapp -- "C:\Documents\Meeting Notes.md" --readonly --line 42
```

The page can retrieve the arguments without putting them in an HTTP request:

```js
const args = new URLSearchParams(location.hash.slice(1)).getAll('zhapp_arg');
const filePath = args[0] || '';
```

Arguments are percent-encoded as UTF-8 in the fragment, so spaces, Unicode,
ampersands, and other URL punctuation round-trip safely. The fragment is
visible to the browser and should not be used for secrets. For convenience,
zhapp also accepts trailing bare positional arguments after the content path;
this supports ordinary Windows file associations such as:

```text
"zhapp.exe" "markdownEditor.zhapp" -- "%1"
```

Use `--` when an application argument begins with a hyphen. zhapp's own
options must remain before the separator. Restart commands use an equivalent
internal `--app-arg` spelling so the authenticated recovery command can keep
the application arguments and its final `--resume-token` placeholder
unambiguous.

An entrypoint can provide a window launch default in its UTF-8 `.permissions`
manifest beside the HTML entrypoint (or beside the entrypoint member in an
archive):

```text
read=true
write=true
scope=content_folder
window=maximized
```

The `window` manifest value is `explicit`, `WIDTHxHEIGHT`, `maximized`, or
`fullscreen`. Command-line settings take precedence over manifest values;
manifest window values take precedence over the saved global window setting;
saved global settings take precedence over built-in defaults. A manifest that
omits `window` leaves the saved global setting in effect. The exact manifest
bytes remain part of the application identity, so changing the declaration has
the existing fresh-permission behavior.

## Application storage

Browser stores such as `localStorage` are keyed by origin, which includes the
port, and zhapp uses a random port, so they do not survive between launches.
An application can instead keep one small file of its own, with no filesystem
permission prompt:

```text
app.html     ->  app.storage          (beside the HTML file)
myapp.zhapp  ->  myapp.storage        (beside the archive on disk, never inside it)
```

Unlike `.permissions`, the storage file is not part of the application
identity, so writing it never invalidates grants. Its content is opaque bytes;
the application chooses the format.

- `GET /__zhapp/storage` returns the whole file, or a 404 error if none exists
  yet.
- `PUT /__zhapp/storage` replaces the whole file atomically and requires a
  `Content-Length`. A body over 1 MB is rejected with 413.
- Both require the same bearer token as the filesystem gateway. The client never
  supplies a path, and the server ignores any `X-Zhapp-Path` or write-mode
  header sent to this route.
- If the folder is not writable (read-only or removable media), `PUT` returns
  an error and the application must handle it.
- Two windows of the same application are last-writer-wins on the whole file.

## Windows build

The authoritative build is the project-local wrapper. From this directory:

```text
set WDK_ROOT=C:\WinDDK7600.16385.1
make.bat -cZ
```

`make.bat` initializes the WDK environment (the `setenv.bat` call may change
the current directory, so it restores this project directory afterwards),
bumps the build counter, runs the shared `..\b.py` harness, and promotes the
resulting binary to `zhapp.exe`. Set `WDK_ROOT` when the kit is not installed
at its default path. Use `-cZ` after source syncs or when stale WDK objects
might exist; do not manually copy a pre-existing executable over the build
output. `make_FM.bat` builds the file-manager configuration
(`ZHAPP_FILE_MANAGER=1`), saves it as `zhapp_fm.exe`, then rebuilds the base
`zhapp.exe` (see "Setup and offline tests" below).

The release version lives in `zhapp.rc` (`FILEVERSION`, currently `0.5`).
The build counter in `build_count.h` is bumped by `scripts\bump_build.py` on
every `make.bat` run and is never hand-edited. `zhapp -h` and
`zhapp --version` print both, e.g. `zhapp 0.5 (build 42)`.

The manual equivalent of `make.bat`, from a WDK 7.1 Free Build Environment
(the `cd` belongs after `setenv.bat`, which changes directory):

```text
call C:\WinDDK7600.16385.1\bin\setenv.bat C:\WinDDK7600.16385.1 fre x64 WIN7 no_oacr
cd /d C:\path\to\zhapp
C:\path\to\python.exe ..\b.py -cZ
```

`..\b.py` is the shared CWD-aware harness: it drives the current directory
and promotes the resulting binary to `zhapp.exe` in this directory. The
expected executable target is `zhapp.exe`.

## Vendored ZIP/Deflate dependency

`vendor\miniz.c` and `vendor\miniz.h` provide the pinned miniz v1.14
single-file release.  The source is compiled by `sources` and the header is a
header-only view of that same source.  Its ZIP reader handles unencrypted
stored and Deflate entries.  zhapp supplies a Windows `ReadFile` callback so
the archive stays on disk and file data is loaded on demand.

The exact upstream tag, commit, URL, and license notice are recorded in
`vendor\README.txt` and `vendor\LICENSE.txt`.  This release was selected for
its explicit MSVC 2008 fixes and C/C++03-friendly implementation, which keeps
the dependency suitable for WDK 7.1 / VC9.

Useful development options are:

```text
zhapp.exe archive.zhapp --no-browser --port 0
zhapp.exe archive.zhapp --ready-file C:\temp\zhapp.ready
zhapp.exe archive.zhapp --idle-timeout 120
zhapp.exe page.html --no-browser --port 0
zhapp.exe archive.zhapp --no-browser --port 43127 --resume-token TOKEN
```

`zhapp -h` (also `-?`, `--help`, `-help`, `/h`, `/?`, `/help`) prints the
release plus build count and the usage text: to the console when launched
from one, or a message box when double-clicked. `zhapp --version` (also
`-V`, `/version`) prints just the `zhapp 0.5 (build N)` line. Help and
version exit with code 0; a usage error prints the same text and exits
with code 2. Arguments after `--` are always application arguments, so
`zhapp content.zhapp -- --help` passes `--help` through instead of
printing help.

The filesystem gateway is available at `/__zhapp/fs/v1/`. The ready URL
includes `#zhapp_token=...&zhapp_idle_timeout=...`; the loaded page sends that
token as an `Authorization: Bearer` header. The token authenticates the
loopback client, but does not by itself grant filesystem access. The first
denied operation opens the native permission dialog. Directory searches stream
NDJSON: one record per matching path, including size/modification metadata,
followed by a final `{"type":"end","count":N}` record; a `200` alone no longer
means success, only the end record does, and skipped folders arrive as warning
records.

`GET /__zhapp/restart-command` uses the same bearer token and returns a
`text/plain` command template with the full executable path, full content path,
actual bound port, `--no-browser`, idle timeout, and a bare `--resume-token`
option. The browser appends the token it already has before placing the final
command on the clipboard. The response is not a token-discovery endpoint.

Media elements cannot send an `Authorization` header, so the read-only
`GET`/`HEAD /__zhapp/fs/v1/stream?t=<token>&p=<base64url path>` route is the
single exception that carries the gateway token in the query string. `p` is
the base64url (no padding) absolute UTF-8 path, as in `X-Zhapp-Path`. It
supports `Range` (`bytes=a-b`, `a-`, `-n`) with `206`/`416`, answers
multi-range as a whole file, and never writes the token or path to logs.
Every other route still requires the bearer header.

## Setup and offline tests

Use Node **24.22.0** (pinned in `cross-platform/.nvmrc`) and Python **3.11.2**
(pinned in `cross-platform/.python-version`). The tests use standard libraries
only. The dependency-free Node package and lockfile belong to the isolated
cross-platform lane; there are no application secrets or `.env` settings to
configure.
From the project directory, run the Windows check command:

```text
test.bat
```

`test.bat` runs the inline JavaScript tests,
then the real executable's functional suite, in the base configuration. Set
`PYTHON` if Python is not on PATH. To also run the file-manager
configuration, build it with `make_FM.bat` (which saves the flag build as
`zhapp_fm.exe`, then rebuilds the base `zhapp.exe`), point
`ZHAPP_FILE_MANAGER_EXE` at the saved file, and run `test.bat` again:

```text
set PYTHON=C:\path\to\python.exe
set ZHAPP_FILE_MANAGER_EXE=C:\path\to\zhapp_fm.exe
test.bat
```

For individual suites during development:

```text
node --test tests/file_browser.test.cjs
node --test tests/photo_organizer.test.cjs
node --test tests/fs_shell.test.cjs
python tests/run_tests.py --exe ./zhapp.exe
python tests/run_tests.py --exe ./zhapp_fm.exe --file-manager
python3 cross-platform/tests/portable_server_test.py
```

For a real-browser keep-alive check, run this Windows batch file after building:

```text
test-keepalive.bat
```

It launches `tests\keepalive-monitor.html` with the native default 60-minute
idle timeout and adds a 30-minute ping interval to the monitor URL. Leave the browser tab open
for as long as desired; the page records every actual attempt in an event log.
The page shows the attempt count, successful/failed counts, last attempt,
response latency, next target time, tab visibility, request timeout, and browser
timer lateness. Each attempt is kept as one complete row containing its
scheduled time, actual start and finish, result, HTTP status or error, and
latency; older rows are not silently dropped. A stalled request is failed after
10 seconds, so a dead endpoint cannot leave the page looking idle forever. Close
the native `zhapp` window when finished. This is a manual browser/timer test, so
it is intentionally separate from the offline automated test suite.

The short diagnostic can still be run with a monitor URL fragment such as
`#zhapp_idle_timeout=300&zhapp_ping_interval=30`; the batch file intentionally
uses the more realistic 60-minute/30-minute scenario.

For a shorter diagnostic cadence, append a fragment such as
`#zhapp_idle_timeout=60&zhapp_ping_interval=7` to the monitor URL. The monitor
also accepts `zhapp_ping_timeout` in that fragment to change the per-request
timeout. The event log is the definitive evidence of how often the browser
actually attempted the keep-alive; each row includes timer lateness rather than
being hidden by a repeating interval.

The test runner creates temporary stored and Deflate archives plus `.html` and
`.htm` files, starts the real GUI executable with browser launch suppressed,
reads the selected port from a ready file, and tests HTTP responses, UTF-8
paths, directory listings, traversal rejection, unsupported methods,
concurrent requests, idle expiration, single-file root/HEAD behavior, and
authenticated filesystem read/write/list/mkdir/move/copy/recycle routes,
asserts that no permanent-delete route exists in base builds (and that the
file-manager routes exist in flag builds), and exercises file and directory
mutations. It also serves the actual
file-browser HTML byte-for-byte and checks its gateway contract using nested,
empty, Unicode/reserved-name, HTML, binary and large-file fixtures, including
bounded API reads at EOF and large reads under client backpressure. Full-file
diagnostic fixtures verify all 10 MiB, including the final marker, plus explicit
server-limit rejection without partial output. Editor fixtures
exercise authenticated atomic replacement, exact Unicode/BOM/CRLF persistence,
shorter and empty replacements, and saved-file read-back and listing metadata.
It uses only Python's standard library.
The offline native suite supplies an internal non-interactive approval
environment variable; it does not bypass the normal interactive dialog for
users. `examples\single.html` remains the minimal unpacked development page.

The JavaScript suite also runs the actual UI event handlers against a minimal
DOM double: folder/parent navigation, literal text, empty directories, stale
response protection, sandbox construction and image URL cleanup. Editor tests
also cover confirmation cancellation/no write, repeated-save confirmation,
dirty-buffer/discard guards, single-flight saving, failure retention, encoding
round trips, full 10 MiB display/edit/save, and binary hex beyond 4 KiB. These
automated checks prove completeness, not actual browser rendering speed. The tray,
file-picker flow and actual visual rendering still need a manual Windows
acceptance check; a DOM double is not a browser-engine rendering test.

## Cross-platform compatibility lane

The repository retains a dependency-free portable implementation under
`cross-platform/zhapp.py` for Linux and other non-Windows development
environments. It is an end-user desktop launcher: Tk provides the small control
window (with a headless console fallback when Tk is unavailable) and a
background thread serves the ZIP/HTML/directory content and authenticated
filesystem gateway. It is not part of the supported Windows release and is not
intended to be deployed as a public server. Linux uses configured authorized
roots (`--root`, defaulting to the launched content's containing folder) and
standard-library filesystem operations; Windows retains the native permission
dialog, tray integration, and Recycle Bin behavior. Outside-root paths fail
with `403 outside_authorized_roots`, and lexical symlinks fail with `403
reparse_point` (native uses `400 reparse_unsupported` for the same class).

The portable lane implements the lifecycle routes (`GET /__zhapp/runtime.js`,
`GET /__zhapp/ping`, authenticated `GET /__zhapp/restart-command`,
authenticated `GET /__zhapp/window` which always reports `disabled`, and
authenticated `POST /__zhapp/shutdown`), application storage
(`GET`/`PUT /__zhapp/storage`, 1 MiB limit), bearer-only in-process clipboard
text (`GET`/`PUT /__zhapp/clipboard/v1/text` backed by one process-wide UTF-8
slot: empty reads return `404 clipboard_empty`, 64 MiB cap; there is no OS
clipboard integration), and the filesystem
`list`/`stats`/`read`/`write`/`mkdir`/`move`/`copy`/`stream` contract,
including the `replace` mtime precondition (`412 mtime_mismatch` with a fresh
`X-Zhapp-Mtime` header, `404` for a vanished file). Listings carry the native
enriched fields (`ctime`, `atime`, `attributes`, `readonly`/`hidden`/`system`/
`reparse`); on POSIX the attribute word is synthesized from mode bits, dotfile
names, and the link bit, while Windows reports the raw `st_file_attributes`
DWORD. `stats` adds `owner` (POSIX uid string, else null), `ownerName`,
empirically probed `access`, and a `locked` flag that is always false (locks
are not probed). `copy` streams NDJSON progress/warning/end records with no
caps, like native; reparse points are skipped with a warning instead of
refusing the request. `stream` is the same single query-token exception as
native (`t` plus base64url `p`), with `Range`/`206`/`416` handling, and its
query is never logged. `open`/`folder`/`save` require deterministic selections
via `--picker-path KIND=PATH` and otherwise return `501 dialog_unavailable`
for headless tests; their advisory hints are validated with the native error
codes. Application arguments (`--app-arg VALUE` or trailing/`--` positionals)
ride the fragment as `zhapp_arg` values and the restart command, which also
repeats each `--root`. There is deliberately no permanent deletion: `POST
/__zhapp/fs/v1/delete` returns `404` and leaves the target in place. `recycle`
is also unimplemented: `POST /__zhapp/fs/v1/recycle` returns `405
method_not_allowed`.

The portable `cross-platform/runtime.js` served at `GET /__zhapp/runtime.js`
is an older minimal keep-alive client (ping scheduling, restart-command
caching, `zhapp:ping-start`/`ping-success`/`ping-failure`/`visibility`/
`runtime-start`/`stop` events). It has no disconnect/reconnect recovery panel
and its event payloads differ from the native built-in runtime documented in
`API onboarding.md`; do not expect runtime parity when exercising demos
without Windows.

Build and run the native Linux lane with:

```sh
docker build --platform=linux/amd64 -f cross-platform/Dockerfile -t zhapp-checks cross-platform
docker run --rm --platform=linux/amd64 --network none zhapp-checks
```

Docker's default command is `xvfb-run -a npm test` within the isolated
cross-platform package. Node 24.22.0 and Python 3.11.2 are pinned in that
package's metadata; the Debian package repository and base-image tag are not
immutable snapshots. The WDK build remains the authoritative Windows release
build.

To run the portable launcher directly:

```sh
python3 cross-platform/zhapp.py examples/file-browser.html --root "$PWD" --no-browser
```

For a ZIP or HTML launched from another location, pass one or more `--root`
options for the folders the application may access. The default root is the
launched content's containing folder. `--ready-file` writes the launch URL for
automation, and `--resume-token` reuses a prior 128-bit capability token.
The portable Tk dialog shows the bound URL and authorized roots, and its Stop
button shuts down the local server. Picker routes can be tested without a GUI:

```sh
python3 cross-platform/zhapp.py examples/file-browser.html --root "$PWD" \
  --no-browser --picker-path open=/tmp/input.txt \
  --picker-path folder=/tmp --picker-path save=/tmp/output.txt
```

## Deploy the demos

Copy the built `zhapp.exe` and either `examples/file-browser.html` or
`examples/photo-organizer.html` together, retaining that relative layout, onto
the target Windows machine. Run the corresponding demo launch command above
there. No Node, Python, npm dependencies or build tools are needed on the
target; those are only development/test tools. Stop the process through the
tray menu when finished to revoke its per-process capability.
This is a local desktop deployment: do not expose the loopback gateway through
a reverse proxy or publish its capability URL.
