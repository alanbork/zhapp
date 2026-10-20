# zhapp — next-session TODO

Only deferred work remains here. The current WDK build, executable, HTTP
server, tray prototype, ZIP/Deflate support, and automated socket tests are
working.

## Product integration

- [ ] Register `.zhapp` per-user as the default opener for the application.
- [ ] Register `.zip` as an optional “Open with zhapp” handler without
      replacing Explorer’s normal ZIP association.
- [ ] Decide whether registration should be performed by a portable helper,
      an installer, or a later first-run action.
- [ ] Add the planned first-run/help dialog (the “not quite splash screen”).
- [ ] Replace the current hidden-window/tray prototype presentation with the
      intended polished status window when the UI direction is ready.
- [ ] Manually accept the file-picker, tray-menu, browser-launch, clipboard,
      keep-alive, stop, and exit flows on Windows.

## Archive and server follow-up

- [ ] Add clearer user-facing diagnostics for malformed archives, encrypted
      entries, unsupported compression methods, and other ZIP failures.
- [ ] Decide whether Zip64 belongs in the first distributable release; it is
      currently deferred.
- [ ] Decide how archive changes on disk should be handled; v1 currently
      opens the archive and serves it on demand without live reload.
- [x] Add the v2 file-access gateway/security design and implement its opt-in
      128-bit-token filesystem gateway for local browser access.

## Build and release - defer to last!!

- [x] Add a project-local build wrapper so the server does not rely on the
      parent directory’s `b.py` for the final distributable project.
- [ ] Validate the native Linux/Tk Docker build-and-test lane on a clean Linux
      machine (`docker build --platform=linux/amd64 -t zhapp-checks .` then
      `docker run --rm --platform=linux/amd64 --network none zhapp-checks`).
      Docker is unavailable in the current Windows workspace; the WDK build
      remains the verified authoritative Windows build.
- [ ] Initialize the local Git checkpoint repository. Keep the live work in
      `C:\share\zhapp` and use Git only for local revision/backup checkpoints;
      do not require check-in/check-out, remotes, GitHub pushes, or pull requests.
- [ ] Add packaging/documentation for producing a `.zhapp` ZIP and for the
      portable/registered Windows distribution.
- [ ] Measure the release binary and optimize toward the approximately 100 KB
      goal if that remains worthwhile; it is an aspiration, not a hard limit.
