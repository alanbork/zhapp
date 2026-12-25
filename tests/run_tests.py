#!/usr/bin/env python3
"""Offline functional tests for the built zhapp executable."""

from __future__ import print_function

import argparse
import base64
import ctypes
import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import traceback
import zipfile
from urllib.parse import parse_qs, urlsplit

try:
    import winreg
except ImportError:
    winreg = None


def check(condition, message):
    if not condition:
        raise AssertionError(message)


class HarnessError(Exception):
    """The rig itself broke (connection, fixture, child process).

    Anything that is not an AssertionError from check() is a harness bug
    or environment problem, never a server contract failure.
    """


# Steps already given their one-line FAIL verdict; the __main__ handler
# must not print a second one for the same failure.
_REPORTED = []


def project_root():
    return os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def report_failure(step, kind, error):
    """One-line verdict on stderr; full traceback goes to a file only."""
    trace_file = os.path.join(project_root(), "last-test-trace.txt")
    try:
        with open(trace_file, "w") as stream:
            stream.write("step: %s\nkind: %s\ndetail: %s\n\n" %
                         (step, kind, error))
            stream.write(traceback.format_exc())
    except OSError:
        trace_file = "<unwritable>"
    print("FAIL step=%s kind=%s detail=%s" % (step, kind, error),
          file=sys.stderr)
    print("trace: %s" % trace_file, file=sys.stderr)
    _REPORTED.append(step)


def make_archive(path, text):
    with zipfile.ZipFile(path, "w", allowZip64=False) as archive:
        stored = zipfile.ZipInfo("site/index.html")
        stored.compress_type = zipfile.ZIP_STORED
        archive.writestr(stored, text.encode("utf-8"))
        archive.writestr("site/style.css", b"body { color: #123456; }",
                         compress_type=zipfile.ZIP_DEFLATED)
        archive.writestr("site/caf\u00e9.txt", "UTF-8 file\n".encode("utf-8"),
                         compress_type=zipfile.ZIP_DEFLATED)
        archive.writestr("site/assets/logo.bin", b"binary\x00payload",
                         compress_type=zipfile.ZIP_STORED)


def make_permission_archive(path, marker, permissions=None):
    if permissions is None:
        permissions = "read=true\nwrite=true\nscope=content_folder\n"
    with zipfile.ZipFile(path, "w", allowZip64=False) as archive:
        archive.writestr("site/index.html",
                         b"<!doctype html><title>permission manifest</title>")
        archive.writestr("site/index.permissions",
                         ("# " + marker + "\n" + permissions).encode("ascii"))


def make_html(path, text):
    with open(path, "w", encoding="utf-8", newline="") as stream:
        stream.write(text)


def make_html_file(workdir, name):
    """Create one single-file fixture under workdir and return its path."""
    path = os.path.join(workdir, name)
    make_html(path, "<!doctype html><title>single file</title>")
    return path


def wait_for_ready(path, process, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            try:
                with open(path, "r", encoding="ascii") as stream:
                    url = stream.read().strip()
            except OSError:
                # The server creates the ready file without sharing, so a
                # poll that lands between creation and close retries below.
                pass
            else:
                if url:
                    return url
        if process.poll() is not None:
            raise AssertionError("zhapp exited before becoming ready: %s" %
                                 process.returncode)
        time.sleep(0.05)
    raise AssertionError("zhapp did not create its ready file")


def split_url(url):
    prefix = "http://127.0.0.1:"
    check(url.startswith(prefix), "unexpected ready URL: %r" % url)
    return int(url[len(prefix):].split("/", 1)[0].split("#", 1)[0])


def token_from_url(url):
    marker = "#zhapp_token="
    check(marker in url, "filesystem token was not included in launch URL")
    token = url.split(marker, 1)[1]
    token = token.split("&", 1)[0]
    check(token and "#" not in token and "/" not in token,
          "filesystem token was malformed")
    return token


def idle_timeout_from_url(url):
    marker = "zhapp_idle_timeout="
    check(marker in url, "idle timeout was not included in launch URL")
    value = url.split(marker, 1)[1].split("&", 1)[0]
    check(value.isdigit() and int(value) > 0,
          "idle timeout metadata was malformed")
    return int(value)


def application_arguments_from_url(url):
    values = parse_qs(urlsplit(url).fragment, keep_blank_values=True)
    return values.get("zhapp_arg", [])


def request(port, method, path, body=None, headers=None, read_delay=0):
    try:
        connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    except (OSError, socket.error) as error:
        raise HarnessError("cannot connect to 127.0.0.1:%s: %s" % (port, error))
    request_headers = {"Connection": "close"}
    if headers:
        request_headers.update(headers)
    try:
        connection.request(method, path, body=body, headers=request_headers)
        response = connection.getresponse()
        if read_delay:
            time.sleep(read_delay)
        data = response.read()
        response_headers = dict((key.lower(), value)
                                for key, value in response.getheaders())
        status = response.status
    except (OSError, socket.error, http.client.HTTPException) as error:
        connection.close()
        raise HarnessError("request %s %s failed: %s" % (method, path, error))
    connection.close()
    return status, response_headers, data


def stop_process(process, context="unknown"):
    if process is None:
        return
    if process.poll() is None:
        # TerminateProcess bypasses WM_CLOSE, C++ destructors, and the tray
        # cleanup path.  Ask the hidden tray window to shut down normally so
        # the test suite does not manufacture stale notification icons.
        user32 = getattr(ctypes, "windll", None)
        window = find_process_window(process) if user32 is not None else None
        if window is not None:
            user32.user32.PostMessageW(window, 0x0010, 0, 0)
            try:
                process.wait(timeout=5)
            except TypeError:
                process.wait()
            except subprocess.TimeoutExpired:
                pass
        if process.poll() is None:
            # This is an emergency fallback only.  It remains necessary for
            # a hung process, but it is intentionally not the normal test
            # teardown because it cannot run application cleanup.
            print("WARNING: test teardown fell back to forced termination for "
                  "pid %s in %s (WM_CLOSE path did not exit)" %
                  (process.pid, context),
                  file=sys.stderr)
            process.terminate()
        try:
            process.wait(timeout=5)
        except TypeError:
            process.wait()
        except subprocess.TimeoutExpired:
            if hasattr(process, "kill"):
                print("WARNING: test teardown escalated to kill for pid %s" %
                      process.pid, file=sys.stderr)
                process.kill()
            process.wait()


def _window_class_name(user32, hwnd):
    """Best-effort window class name; never raises."""
    try:
        buffer = ctypes.create_unicode_buffer(256)
        length = user32.GetClassNameW(hwnd, buffer, 256)
    except Exception:
        return "<query-failed>"
    if length <= 0:
        return "<unknown>"
    return buffer.value


def _list_process_windows(process):
    """Return every top-level HWND owned by pid, in EnumWindows order."""
    user32 = ctypes.windll.user32
    callback_type = ctypes.WINFUNCTYPE(ctypes.c_bool,
                                       ctypes.c_void_p, ctypes.c_void_p)
    windows = []

    def inspect_window(hwnd, unused):
        process_id = ctypes.c_ulong()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(process_id))
        if process_id.value == process.pid:
            windows.append(hwnd)
        return True

    callback = callback_type(inspect_window)
    user32.EnumWindows(callback, 0)
    return windows


def find_process_window(process):
    """Return the top-level hidden window owned by a process, if any."""
    candidates = _list_process_windows(process)
    if not candidates:
        return None
    # Prefer the real hidden server window over IME and other helper windows;
    # fall back to the first match.
    user32 = ctypes.windll.user32
    for hwnd in candidates:
        if _window_class_name(user32, hwnd) == "zhapp.server.window":
            return hwnd
    return candidates[0]


def post_resume_message(process):
    """Send the Windows resume notification to the process's hidden window."""
    user32 = ctypes.windll.user32
    window = find_process_window(process)
    check(window is not None,
          "could not find zhapp's hidden window while testing resume grace")
    check(user32.PostMessageW(window, 0x0218, 0x0012, 0),
          "could not post the Windows resume notification")


def run_one(executable, archive_path, workdir, idle_seconds=120):
    ready_path = os.path.join(workdir, "ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", str(idle_seconds)]
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        check(idle_timeout_from_url(launch_url) == idle_seconds,
              "ready URL did not carry the configured idle timeout")

        status, headers, body = request(port, "GET", "/__zhapp/runtime.js")
        if status == 404:
            raise AssertionError(
                "stale binary: built-in /__zhapp/runtime.js is unavailable; rebuild zhapp.exe")
        check(status == 200, "runtime.js status was %s" % status)
        check(headers.get("content-type", "").startswith("application/javascript"),
              "runtime.js MIME type was wrong")
        check("no-store" in headers.get("cache-control", "").lower(),
              "runtime.js response was cacheable")
        check(headers.get("x-content-type-options", "").lower() == "nosniff",
              "runtime.js omitted nosniff")
        check(b"window" in body and b"/__zhapp/ping" in body and
              b"/__zhapp/restart-command" in body,
              "runtime.js did not contain the built-in runtime")

        status, headers, body = request(port, "HEAD", "/__zhapp/runtime.js")
        check(status == 405, "runtime.js unexpectedly allowed HEAD")

        status, headers, body = request(port, "GET", "/")
        check(status == 200, "root status was %s" % status)
        check(b"zhapp test page" in body, "root index was not served")
        check(headers.get("content-type", "").startswith("text/html"),
              "root MIME type was wrong")

        status, headers, body = request(port, "GET", "/style.css")
        check(status == 200 and b"#123456" in body,
              "Deflate-compressed CSS was not served")

        status, headers, body = request(port, "GET", "/caf%C3%A9.txt")
        check(status == 200 and b"UTF-8 file" in body,
              "UTF-8 member path was not served")

        status, headers, body = request(port, "HEAD", "/style.css")
        check(status == 200 and body == b"", "HEAD returned a body")
        check(int(headers.get("content-length", "-1")) > 0,
              "HEAD omitted Content-Length")

        status, headers, body = request(port, "GET", "/assets/")
        check(status == 200 and b"logo.bin" in body,
              "directory listing was not served")

        status, headers, body = request(port, "GET", "/assets")
        check(status == 301 and headers.get("location", "").endswith("/"),
              "directory redirect was not served")

        status, headers, body = request(port, "GET", "/missing.txt")
        check(status == 404, "missing member status was %s" % status)

        status, headers, body = request(port, "GET", "/../outside.txt")
        check(status == 403, "dot-dot path was not rejected")

        status, headers, body = request(port, "POST", "/")
        check(status == 405, "unsupported method status was %s" % status)

        results = []
        errors = []

        def worker():
            try:
                results.append(request(port, "GET", "/style.css")[0])
            except Exception as error:  # pragma: no cover - diagnostic path
                errors.append(error)

        threads = [threading.Thread(target=worker) for _ in range(8)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        check(not errors and results == [200] * 8,
              "concurrent requests failed: %r %r" % (results, errors))
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_application_arguments_test(executable, archive_path, workdir):
    """Verify -- arguments survive Windows parsing and URL-fragment encoding."""
    ready_path = os.path.join(workdir, "arguments-ready-%d.txt" % os.getpid())
    expected = [
        "agents.md",
        "C:\\Documents\\Meeting Notes.md",
        "--readonly",
        "snow ☃ & 100%.md",
        "",
    ]
    command = [executable, archive_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", "120", "--"] + expected
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        check(application_arguments_from_url(launch_url) == expected,
              "application arguments did not round-trip through the launch URL")
        token = token_from_url(launch_url)
        status, unused_headers, body = request(
            split_url(launch_url), "GET", "/__zhapp/restart-command",
            headers={"Authorization": "Bearer " + token})
        check(status == 200, "restart command failed for application arguments")
        restart_command = body.decode("utf-8")
        check('--app-arg "agents.md"' in restart_command and
              '--app-arg "C:\\Documents\\Meeting Notes.md"' in restart_command and
              restart_command.rstrip().endswith("--resume-token"),
              "restart command did not preserve application arguments")
    finally:
        stop_process(process, "run_application_arguments_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)

    association_ready = os.path.join(
        workdir, "association-arguments-ready-%d.txt" % os.getpid())
    association_argument = "C:\\Association Folder\\selected file.md"
    process = subprocess.Popen(
        [executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", association_ready, "--idle-timeout", "120",
         association_argument],
        cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(association_ready, process)
        check(application_arguments_from_url(launch_url) == [association_argument],
              "bare association argument did not round-trip through the launch URL")
    finally:
        stop_process(process, "run_application_arguments_test_association")
        if os.path.exists(association_ready):
            os.unlink(association_ready)


def run_idle_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "idle-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", "2"]
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        wait_for_ready(ready_path, process)
        deadline = time.time() + 7
        while time.time() < deadline and process.poll() is None:
            time.sleep(0.1)
        check(process.poll() is not None, "idle timeout did not stop the process")
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_shutdown_log_test(executable, archive_path, workdir):
    """Verify clean idle shutdown records the active endpoint and reason."""
    test_executable = os.path.join(workdir, "zhapp-log-test.exe")
    ready_path = os.path.join(workdir, "log-ready-%d.txt" % os.getpid())
    log_path = os.path.join(workdir, "zhapp-shutdown.log")
    shutil.copy2(executable, test_executable)
    process = subprocess.Popen(
        [test_executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", ready_path, "--idle-timeout", "2"],
        cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        deadline = time.time() + 7
        while time.time() < deadline and process.poll() is None:
            time.sleep(0.1)
        check(process.poll() is not None,
              "clean idle shutdown did not stop the process")
        check(not os.path.exists(ready_path),
              "clean idle shutdown did not remove the ready file")
        check(os.path.isfile(log_path),
              "clean idle shutdown did not create the adjacent log")
        with open(log_path, "r", encoding="ascii") as stream:
            records = stream.read().splitlines()
        check(any(line.startswith("event=STARTED ") for line in records),
              "shutdown log did not record startup")
        shutdown_records = [line for line in records
                            if line.startswith("event=SHUTDOWN ")]
        check(shutdown_records, "shutdown log did not record shutdown")
        record = shutdown_records[-1]
        check("port=%d " % port in record,
              "shutdown log recorded the wrong port")
        check("bearer_token=%s " % token in record,
              "shutdown log did not record the bearer token")
        check("reason=idle-timeout" in record,
              "shutdown log recorded the wrong shutdown reason")
    finally:
        stop_process(process)
        for path in (ready_path, test_executable, log_path):
            if os.path.exists(path):
                os.unlink(path)


def run_wm_close_shutdown_log_test(executable, archive_path, workdir):
    """Verify WM_CLOSE reaches tray deletion and a clean process exit."""
    test_executable = os.path.join(workdir, "zhapp-wm-close-test.exe")
    ready_path = os.path.join(workdir, "wm-close-ready-%d.txt" % os.getpid())
    log_path = os.path.join(workdir, "zhapp-shutdown.log")
    shutil.copy2(executable, test_executable)
    process = subprocess.Popen(
        [test_executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", ready_path, "--idle-timeout", "120"],
        cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        window = find_process_window(process)
        check(window is not None,
              "WM_CLOSE test could not find zhapp's hidden window")
        check(ctypes.windll.user32.PostMessageW(window, 0x0010, 0, 0),
              "WM_CLOSE test could not post WM_CLOSE")
        process.wait(timeout=5)
        check(process.returncode == 0,
              "WM_CLOSE test did not exit cleanly: %s" % process.returncode)
        check(not os.path.exists(ready_path),
              "WM_CLOSE test did not remove the ready file")
        check(os.path.isfile(log_path),
              "WM_CLOSE test did not create the adjacent log")
        with open(log_path, "r", encoding="ascii") as stream:
            records = stream.read().splitlines()
        matching = [line for line in records
                    if "bearer_token=%s " % token in line]
        check(any(line.startswith("event=WM_CLOSE ") and
                  "reason=window-close" in line for line in matching),
              "WM_CLOSE test did not record the WM_CLOSE path for port %d" % port)
        check(any(line.startswith("event=TRAY_DELETE ") and
                  "attempted=1" in line and "result=1" in line
                  for line in matching),
              "WM_CLOSE test did not record successful tray deletion")
        check(any(line.startswith("event=CLEAN_EXIT ") for line in matching),
              "WM_CLOSE test did not record a clean process exit")
        shutdown_index = next(index for index, line in enumerate(matching)
                              if line.startswith("event=SHUTDOWN "))
        tray_delete_index = next(index for index, line in enumerate(matching)
                                 if line.startswith("event=TRAY_DELETE ") and
                                 "attempted=1" in line)
        check(tray_delete_index < shutdown_index,
              "tray deletion was not recorded before shutdown logging")
    finally:
        stop_process(process)
        for path in (ready_path, test_executable, log_path):
            if os.path.exists(path):
                os.unlink(path)


def run_shutdown_api_test(executable, archive_path, workdir):
    """Verify the unconditional POST /__zhapp/shutdown fallback."""
    test_executable = os.path.join(workdir, "zhapp-shutdown-api-test.exe")
    ready_path = os.path.join(workdir, "shutdown-api-ready-%d.txt" % os.getpid())
    log_path = os.path.join(workdir, "zhapp-shutdown.log")
    shutil.copy2(executable, test_executable)
    process = subprocess.Popen(
        [test_executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", ready_path, "--idle-timeout", "120"],
        cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        target = "/__zhapp/shutdown"
        check(request(port, "POST", target)[0] == 401,
              "shutdown accepted a missing token")
        check(request(port, "POST", target,
                      headers={"Authorization": "Bearer [REDACTED]"})[0] == 401,
              "shutdown accepted an invalid token")
        check(request(port, "GET", target, headers=auth)[0] == 405,
              "shutdown accepted GET")
        check(request(port, "HEAD", target, headers=auth)[0] == 405,
              "shutdown accepted HEAD")
        check(process.poll() is None,
              "shutdown rejections stopped the server")
        status, headers, body = request(port, "POST", target, headers=auth)
        check(status == 200, "shutdown status was %s" % status)
        check(headers.get("content-type", "").startswith("application/json"),
              "shutdown response was not JSON")
        check(headers.get("cache-control") == "no-store",
              "shutdown response was cacheable")
        check(json.loads(body.decode("utf-8")) == {"shutdown": True},
              "shutdown body was %r" % body)
        process.wait(timeout=5)
        check(process.returncode == 0,
              "shutdown did not exit cleanly: %s" % process.returncode)
        check(not os.path.exists(ready_path),
              "shutdown did not remove the ready file")
        check(os.path.isfile(log_path),
              "shutdown did not create the adjacent log")
        with open(log_path, "r", encoding="ascii") as stream:
            records = stream.read().splitlines()
        matching = [line for line in records
                    if "bearer_token=%s " % token in line]
        check(any(line.startswith("event=SHUTDOWN ") and
                  "reason=api-shutdown" in line for line in matching),
              "shutdown did not record reason=api-shutdown for port %d" % port)
        check(any(line.startswith("event=TRAY_DELETE ") and
                  "attempted=1" in line and "result=1" in line
                  for line in matching),
              "shutdown did not record successful tray deletion")
        check(any(line.startswith("event=CLEAN_EXIT ") for line in matching),
              "shutdown did not record a clean process exit")
        shutdown_index = next(index for index, line in enumerate(matching)
                              if line.startswith("event=SHUTDOWN "))
        tray_delete_index = next(index for index, line in enumerate(matching)
                                 if line.startswith("event=TRAY_DELETE ") and
                                 "attempted=1" in line)
        check(tray_delete_index < shutdown_index,
              "tray deletion was not recorded before shutdown logging")
    finally:
        stop_process(process)
        for path in (ready_path, test_executable, log_path):
            if os.path.exists(path):
                os.unlink(path)


def run_resume_grace_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "resume-grace-ready-%d.txt" % os.getpid())
    process = subprocess.Popen(
        [executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", ready_path, "--idle-timeout", "2"],
        cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        wait_for_ready(ready_path, process)
        post_resume_message(process)
        time.sleep(3.5)
        check(process.poll() is None,
              "resume notification did not provide idle-timeout grace")
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_keepalive_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "keepalive-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", "2"]
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        port = split_url(wait_for_ready(ready_path, process))
        for _ in range(6):
            status, headers, body = request(port, "GET", "/__zhapp/ping")
            check(status == 200 and body == b"",
                  "keepalive ping failed while preserving server liveness")
            time.sleep(0.4)
        check(process.poll() is None,
              "keepalive pings did not prevent idle expiration")

        deadline = time.time() + 7
        while time.time() < deadline and process.poll() is None:
            time.sleep(0.1)
        check(process.poll() is not None,
              "server did not expire after keepalive pings stopped")
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_single_file(executable, html_path, workdir):
    ready_path = os.path.join(workdir, "html-ready-%d.txt" % os.getpid())
    command = [executable, html_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        port = split_url(wait_for_ready(ready_path, process))

        status, headers, body = request(port, "GET", "/")
        check(status == 200 and body == b"<!doctype html><title>single file</title>",
              "single HTML file was not served at root")
        check(headers.get("content-type", "").startswith("text/html"),
              "single HTML file MIME type was wrong")

        status, headers, body = request(port, "HEAD", "/")
        check(status == 200 and body == b"", "single-file HEAD returned a body")
        check(int(headers.get("content-length", "-1")) == len(
            b"<!doctype html><title>single file</title>"),
              "single-file HEAD omitted the correct Content-Length")

        status, headers, body = request(port, "GET", "/other.html")
        check(status == 404, "single-file non-root path status was %s" % status)

        status, headers, body = request(port, "POST", "/")
        check(status == 405, "single-file unsupported method status was %s" % status)
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_gateway_test(executable, archive_path, workdir, file_manager=False):
    ready_path = os.path.join(workdir, "gateway-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    test_environment = os.environ.copy()
    test_environment["ZHAPP_TEST_AUTO_GRANT"] = "1"
    process = subprocess.Popen(
        command, cwd=workdir,
        env=test_environment,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}

        status, headers, body = request(
            port, "GET", "/__zhapp/restart-command", headers=auth)
        check(status == 200, "restart-command status was %s" % status)
        check(headers.get("content-type", "").startswith("text/plain"),
              "restart-command did not return plain text")
        check(headers.get("cache-control") == "no-store",
              "restart-command response was cacheable")
        restart_command = body.decode("utf-8").strip()
        check(token not in restart_command,
              "restart-command response disclosed the bearer token")
        check('"%s"' % os.path.abspath(executable) in restart_command and
              '"%s"' % os.path.abspath(archive_path) in restart_command,
              "restart-command omitted an absolute executable or content path")
        check("--port %d" % port in restart_command and
              "--no-browser" in restart_command and
              "--idle-timeout 120" in restart_command and
              restart_command.endswith("--resume-token"),
              "restart-command omitted effective restart arguments")
        status, headers, body = request(
            port, "GET", "/__zhapp/restart-command")
        check(status == 401, "restart-command accepted a missing token")
        status, headers, body = request(
            port, "GET", "/__zhapp/restart-command",
            headers={"Authorization": "Bearer deliberately-invalid"})
        check(status == 401, "restart-command accepted an invalid token")

        # Native picker routes are authenticated before any modal dialog can
        # be requested. Keep these checks noninteractive: successful picker
        # selection is covered by the manual Windows acceptance flow.
        dialog_requests = (
            ("POST", "/__zhapp/fs/v1/open", b"{}"),
            ("POST", "/__zhapp/fs/v1/folder", b"{}"),
            ("PUT", "/__zhapp/fs/v1/save", b"picker bytes"),
        )
        for method, target, dialog_body in dialog_requests:
            denied_headers = {"Content-Type": "application/json" if method == "POST" else "application/octet-stream"}
            status, headers, body = request(
                port, method, target, body=dialog_body, headers=denied_headers)
            check(status == 401,
                  "native dialog route accepted a missing token: %s" % target)
            denied_headers["Authorization"] = "Bearer deliberately-invalid"
            status, headers, body = request(
                port, method, target, body=dialog_body, headers=denied_headers)
            check(status == 401,
                  "native dialog route accepted an invalid token: %s" % target)

        # The mutation surface is deliberately finite.  In base builds
        # recycle is the destructive-looking operation and there is no
        # permanent-delete route; file-manager builds expose it.  Keep this
        # assertion separate from the directory coverage so a stale
        # executable still reports the route-policy result.
        mutation_headers = dict(auth)
        mutation_headers["Content-Type"] = "application/json"
        delete_body = json.dumps({
            "path": os.path.join(workdir, "must-not-delete")
        }).encode("utf-8")
        if file_manager:
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/delete", body=b"{}",
                headers=mutation_headers)
            check(status == 400,
                  "file-manager build did not expose the delete route")
            status, headers, body = request(
                port, "DELETE", "/__zhapp/fs/v1/delete", body=delete_body,
                headers=mutation_headers)
            check(status == 405,
                  "file-manager delete accepted a wrong method")
        else:
            for method in ("POST", "DELETE"):
                status, headers, body = request(
                    port, method, "/__zhapp/fs/v1/delete", body=delete_body,
                    headers=mutation_headers)
                check(status == 404,
                      "filesystem gateway unexpectedly exposed a permanent-delete route")

        # mkdir and directory mutations are part of the current gateway API.
        # A 404 (or the old directory_unsupported response) identifies a
        # checked-in binary that predates this API rather than a test
        # fixture failure; retain that distinction in the diagnostic.
        mkdir_target = os.path.join(workdir, "mutation-created-directory")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/mkdir",
            body=json.dumps({"path": mkdir_target}).encode("utf-8"),
            headers=mutation_headers)
        if status == 404:
            raise AssertionError(
                "stale binary: filesystem gateway does not expose /mkdir; rebuild zhapp.exe")
        check(status == 200, "filesystem mkdir status was %s: %r" % (status, body))
        check(os.path.isdir(mkdir_target),
              "filesystem mkdir did not create the requested directory")

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/list",
            body=json.dumps({"directory": workdir, "glob": "*.txt"}),
            headers={"Content-Type": "application/json"})
        check(status == 401, "filesystem gateway accepted a missing token")

        target = os.path.join(workdir, "gateway-written.txt")
        encoded_path = base64.urlsafe_b64encode(
            target.encode("utf-8")).rstrip(b"=").decode("ascii")
        payload = b"gateway write payload\n"
        write_headers = dict(auth)
        write_headers.update({
            "Content-Type": "application/octet-stream",
            "X-Zhapp-Path": encoded_path,
            "X-Zhapp-Write-Mode": "replace",
        })
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload,
            headers=write_headers)
        check(status == 200, "filesystem write status was %s: %r" %
              (status, body))
        write_result = json.loads(body.decode("utf-8"))
        check(write_result["bytesWritten"] == len(payload),
              "filesystem write byte count was wrong")

        read_body = json.dumps({"path": target}).encode("utf-8")
        read_headers = dict(auth)
        read_headers["Content-Type"] = "application/json"
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/read", body=read_body,
            headers=read_headers)
        check(status == 200 and body == payload,
              "filesystem read did not return the written bytes")
        check(headers.get("x-zhapp-size") == str(len(payload)),
              "filesystem read omitted size metadata")

        stat_body = json.dumps({"path": target, "offset": 0, "length": 0}).encode("utf-8")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/read", body=stat_body,
            headers=read_headers)
        check(status == 200 and body == b"",
              "zero-byte filesystem read did not return an empty body")
        check(headers.get("x-zhapp-size") == str(len(payload)) and
              headers.get("x-zhapp-mtime", "").isdigit(),
              "zero-byte filesystem read omitted total-size or modification metadata")

        # File-management operations use the same authenticated JSON gateway.
        mutation_source = os.path.join(workdir, "mutation-source.jpg")
        mutation_move = os.path.join(workdir, "mutation-renamed.jpg")
        mutation_copy = os.path.join(workdir, "mutation-copy.jpg")
        mutation_trash = os.path.join(workdir, "mutation-trash.jpg")
        with open(mutation_source, "wb") as stream:
            stream.write(b"mutation payload")
        with open(mutation_trash, "wb") as stream:
            stream.write(b"recycle payload")

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/move",
            body=json.dumps({"source": mutation_source,
                             "destination": mutation_move}).encode("utf-8"),
            headers=mutation_headers)
        check(status == 200, "filesystem move status was %s: %r" %
              (status, body))
        check(not os.path.exists(mutation_source) and
              os.path.isfile(mutation_move),
              "filesystem move did not rename the source")

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/copy",
            body=json.dumps({"source": mutation_move,
                             "destination": mutation_copy}).encode("utf-8"),
            headers=mutation_headers)
        check(status == 200 and os.path.isfile(mutation_copy),
               "filesystem copy did not create the destination")
        copy_warnings, copy_end = _mutation_end(body, "copy")
        check(copy_end["source"] == mutation_move and
              copy_end["destination"] == mutation_copy and
              copy_end["entries"] == 1 and copy_end["skipped"] == 0 and
              copy_end["bytes"] == len(b"mutation payload") and
              not copy_warnings,
              "single-file copy misreported its end record: %r" % (copy_end,))
        with open(mutation_copy, "rb") as stream:
            check(stream.read() == b"mutation payload",
                   "filesystem copy changed the file bytes")

        mutation_source_dir = os.path.join(workdir, "mutation-directory-source")
        mutation_source_nested = os.path.join(mutation_source_dir, "nested")
        mutation_move_dir = os.path.join(workdir, "mutation-directory-moved")
        mutation_copy_dir = os.path.join(workdir, "mutation-directory-copy")
        os.mkdir(mutation_source_dir)
        os.mkdir(mutation_source_nested)
        mutation_nested_file = os.path.join(mutation_source_nested, "child.txt")
        with open(mutation_nested_file, "wb") as stream:
            stream.write(b"directory mutation payload")

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/move",
            body=json.dumps({"source": mutation_source_dir,
                             "destination": mutation_move_dir}).encode("utf-8"),
            headers=mutation_headers)
        if status == 404 or (status == 400 and
                             json.loads(body.decode("utf-8")).get("error", {}).get("code") ==
                             "directory_unsupported"):
            raise AssertionError(
                "stale binary: directory move is not supported; rebuild zhapp.exe")
        check(status == 200, "directory move status was %s: %r" % (status, body))
        check(not os.path.exists(mutation_source_dir) and
              os.path.isdir(mutation_move_dir) and
              os.path.isfile(os.path.join(mutation_move_dir, "nested", "child.txt")),
              "filesystem move did not rename the directory tree")

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/copy",
            body=json.dumps({"source": mutation_move_dir,
                             "destination": mutation_copy_dir}).encode("utf-8"),
            headers=mutation_headers)
        if status == 404 or (status == 400 and
                             json.loads(body.decode("utf-8")).get("error", {}).get("code") ==
                             "directory_unsupported"):
            raise AssertionError(
                "stale binary: directory copy is not supported; rebuild zhapp.exe")
        check(status == 200, "directory copy status was %s: %r" % (status, body))
        dir_warnings, dir_end = _mutation_end(body, "copy")
        check(dir_end["entries"] == 3 and dir_end["skipped"] == 0 and
              dir_end["bytes"] == len(b"directory mutation payload") and
              not dir_warnings,
              "directory copy misreported its end record: %r" % (dir_end,))
        check(os.path.isdir(mutation_move_dir) and os.path.isdir(mutation_copy_dir),
              "filesystem copy did not preserve the source and create the directory")
        with open(os.path.join(mutation_copy_dir, "nested", "child.txt"), "rb") as stream:
            check(stream.read() == b"directory mutation payload",
                  "recursive directory copy changed the nested file bytes")

        mutation_empty_dir = os.path.join(workdir, "mutation-empty-source")
        mutation_empty_copy = os.path.join(workdir, "mutation-empty-copy")
        os.mkdir(mutation_empty_dir)
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/copy",
            body=json.dumps({"source": mutation_empty_dir,
                             "destination": mutation_empty_copy}).encode("utf-8"),
            headers=mutation_headers)
        check(status == 200 and os.path.isdir(mutation_empty_copy),
              "filesystem copy did not preserve an empty directory")
        empty_warnings, empty_end = _mutation_end(body, "copy")
        check(empty_end["entries"] == 1 and empty_end["skipped"] == 0 and
              empty_end["bytes"] == 0 and not empty_warnings,
              "empty directory copy misreported its end record: %r" %
              (empty_end,))

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/recycle",
            body=json.dumps({"paths": [mutation_copy_dir]}).encode("utf-8"),
            headers=mutation_headers)
        if status == 404 or (status == 400 and
                             json.loads(body.decode("utf-8")).get("error", {}).get("code") ==
                             "directory_unsupported"):
            raise AssertionError(
                "stale binary: directory recycle is not supported; rebuild zhapp.exe")
        check(status == 200 and not os.path.exists(mutation_copy_dir),
              "filesystem recycle did not move the directory tree to the Recycle Bin")

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/recycle",
            body=json.dumps({"paths": [mutation_trash]}).encode("utf-8"),
            headers=mutation_headers)
        check(status == 200 and not os.path.exists(mutation_trash),
              "filesystem recycle did not remove the source from its directory: status=%s body=%r exists=%s" %
              (status, body, os.path.exists(mutation_trash)))

        # Mtime precondition: a chained write echoes the previous mtime, a stale
        # snapshot fails with 412 plus a fresh header, and the fresh value proceeds.
        mtime_file = os.path.join(workdir, "gateway-written.txt")
        mtime_path_header = base64.urlsafe_b64encode(
            mtime_file.encode("utf-8")).decode("ascii").rstrip("=")
        mtime_read_headers = dict(auth)
        mtime_read_headers["Content-Type"] = "application/json"
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/read",
            body=json.dumps({"path": mtime_file, "offset": 0, "length": 0}).encode("utf-8"),
            headers=mtime_read_headers)
        snapshot_mtime = int(headers.get("x-zhapp-mtime", "0"))
        check(status == 200 and snapshot_mtime > 0,
              "stat read did not provide an X-Zhapp-Mtime header: %s %r" % (status, headers))
        mtime_headers = dict(auth)
        mtime_headers["Content-Type"] = "application/octet-stream"
        mtime_headers["X-Zhapp-Path"] = mtime_path_header
        mtime_headers["X-Zhapp-Write-Mode"] = "replace"
        mtime_headers["X-Zhapp-Mtime"] = str(snapshot_mtime)
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload, headers=mtime_headers)
        check(status == 200,
              "chained write echoing the previous mtime was rejected: %s %r" % (status, body))
        mtime_headers["X-Zhapp-Mtime"] = str(snapshot_mtime - 1)
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload, headers=mtime_headers)
        check(status == 412 and headers.get("x-zhapp-mtime", "").isdigit(),
              "stale mtime write did not fail with 412 and a fresh mtime: %s %r" % (status, headers))
        mtime_headers["X-Zhapp-Mtime"] = headers.get("x-zhapp-mtime", "")
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload, headers=mtime_headers)
        check(status == 200,
              "write retried with the fresh 412 mtime was rejected: %s %r" % (status, body))

        # Two more chained hops: echo each write response's mtime with no read
        # between.  The snapshot must come from the *previous write's* body --
        # the value carried on a 412 belongs to the pre-retry state and is stale
        # as soon as the retry lands.  These writes run back to back, so each
        # echo typically equals the current mtime, exercising the <= comparison.
        for hop in (1, 2):
            mtime_headers["X-Zhapp-Mtime"] = str(
                json.loads(body.decode("utf-8"))["mtime"])
            status, headers, body = request(
                port, "PUT", "/__zhapp/fs/v1/write", body=payload,
                headers=mtime_headers)
            check(status == 200,
                  "chained write %d without an intervening read was rejected "
                  "(the <= comparison must absorb same-millisecond saves): %s %r" %
                  (hop, status, body))

        # append ignores the precondition entirely.
        append_file = os.path.join(workdir, "gateway-append.txt")
        append_path_header = base64.urlsafe_b64encode(
            append_file.encode("utf-8")).decode("ascii").rstrip("=")
        append_headers = dict(mtime_headers)
        append_headers["X-Zhapp-Path"] = append_path_header
        append_headers["X-Zhapp-Write-Mode"] = "append"
        append_headers["X-Zhapp-Mtime"] = "1"
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload,
            headers=append_headers)
        check(status == 200,
              "append write was gated on the mtime header: %s %r" % (status, body))

        # A header that is not a decimal millisecond value rejects the request.
        for malformed in ("", "abc", "-1", "1.5", "9" * 24):
            bad_headers = dict(mtime_headers)
            bad_headers["X-Zhapp-Mtime"] = malformed
            status, headers, body = request(
                port, "PUT", "/__zhapp/fs/v1/write", body=payload,
                headers=bad_headers)
            check(status == 400,
                  "malformed X-Zhapp-Mtime %r was not rejected: %s %r" %
                  (malformed, status, body))

        # A directory destination is a type error, not a conflict.  The type
        # check must win over the mtime comparison, so send a deliberately
        # stale snapshot and still expect 400 rather than 412.
        directory_target = os.path.join(workdir, "mtime-directory-target")
        os.makedirs(directory_target, exist_ok=True)
        directory_headers = dict(mtime_headers)
        directory_headers["X-Zhapp-Path"] = base64.urlsafe_b64encode(
            directory_target.encode("utf-8")).decode("ascii").rstrip("=")
        directory_headers["X-Zhapp-Mtime"] = str(snapshot_mtime)
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload,
            headers=directory_headers)
        check(status == 400 and b"not_a_file" in body,
              "directory write target did not fail as not_a_file: %s %r" %
              (status, body))

        # A vanished file is a recreate decision (404), never a conflict (412).
        vanished = os.path.join(workdir, "mtime-vanished.txt")
        vanished_headers = dict(mtime_headers)
        vanished_headers["X-Zhapp-Path"] = base64.urlsafe_b64encode(
            vanished.encode("utf-8")).decode("ascii").rstrip("=")
        vanished_headers.pop("X-Zhapp-Mtime", None)  # no snapshot: unconditional create
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload,
            headers=vanished_headers)
        check(status == 200, "vanished-file fixture write failed: %s" % status)
        vanished_headers["X-Zhapp-Mtime"] = str(
            json.loads(body.decode("utf-8"))["mtime"])
        os.unlink(vanished)
        status, headers, body = request(
            port, "PUT", "/__zhapp/fs/v1/write", body=payload,
            headers=vanished_headers)
        check(status == 404 and b"not_found" in body,
              "write to a vanished file did not report 404 not_found: %s %r" %
              (status, body))

        # Host-chosen destinations discard the client's snapshot rather than 412.
        # With no --storage path this answers 404 storage_unavailable; the
        # assertion is only that a stale header never surfaces as a conflict.
        storage_headers = dict(auth)
        storage_headers["Content-Type"] = "application/octet-stream"
        storage_headers["X-Zhapp-Write-Mode"] = "replace"
        storage_headers["X-Zhapp-Mtime"] = "1"
        status, headers, body = request(
            port, "PUT", "/__zhapp/storage", body=b"{}", headers=storage_headers)
        check(status != 412,
              "storage PUT honoured a client snapshot: %s %r" % (status, body))

        concurrent_results = []
        concurrent_errors = []

        def read_worker():
            try:
                concurrent_results.append(request(
                    port, "POST", "/__zhapp/fs/v1/read", body=read_body,
                    headers=read_headers)[0])
            except Exception as error:  # pragma: no cover - diagnostic path
                concurrent_errors.append(error)

        threads = [threading.Thread(target=read_worker) for _ in range(4)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        check(not concurrent_errors and concurrent_results == [200] * 4,
              "concurrent filesystem reads failed: %r %r" %
              (concurrent_results, concurrent_errors))

        list_body = json.dumps({
            "directory": workdir, "glob": "gateway-written.txt"
        }).encode("utf-8")
        list_headers = dict(auth)
        list_headers["Content-Type"] = "application/json"
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/list", body=list_body,
            headers=list_headers)
        check(status == 200, "filesystem list status was %s" % status)
        check(headers.get("content-type", "").startswith("application/x-ndjson"),
              "filesystem list did not use NDJSON")
        records = [json.loads(line) for line in
                   body.decode("utf-8").splitlines() if line]
        check(records and records[-1].get("type") == "end",
              "filesystem list did not include its NDJSON end record")
        records = records[:-1]
        check(len(records) == 1 and records[0]["name"] == "gateway-written.txt",
              "filesystem list did not return the written file")
        check(records[0]["size"] == len(payload) and records[0]["mtimeUtc"],
              "filesystem list omitted file metadata")
        check(isinstance(records[0].get("ctime"), int) and
              isinstance(records[0].get("atime"), int) and
              isinstance(records[0].get("attributes"), int),
              "filesystem list omitted creation/access/attribute metadata")
        check(isinstance(records[0].get("readonly"), bool) and
              isinstance(records[0].get("hidden"), bool) and
              isinstance(records[0].get("system"), bool) and
              isinstance(records[0].get("reparse"), bool),
              "filesystem list omitted attribute flags")

        # Batch stats: one trip for arbitrary paths, same record shape as
        # list, per-entry errors instead of one bad path failing the batch.
        stats_body = json.dumps({"paths": [target, workdir, "relative",
                                           os.path.join(workdir, "no-such-file")]}).encode("utf-8")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/stats", body=stats_body,
            headers=list_headers)
        check(status == 200, "filesystem stats status was %s" % status)
        check(headers.get("content-type", "").startswith("application/x-ndjson"),
              "filesystem stats did not use NDJSON")
        stats_records = [json.loads(line) for line in
                         body.decode("utf-8").splitlines() if line]
        check(stats_records and stats_records[-1].get("type") == "end" and
              stats_records[-1].get("count") == 4,
              "filesystem stats omitted/miscounted its NDJSON end record")
        stats_entries = stats_records[:-1]
        check(len(stats_entries) == 4, "filesystem stats dropped a record")
        check(stats_entries[0].get("path") == target and
              stats_entries[0].get("size") == len(payload) and
              stats_entries[0].get("kind") == "file" and
              isinstance(stats_entries[0].get("ctime"), int),
              "filesystem stats omitted file metadata")
        check(stats_entries[1].get("kind") == "directory" and
              stats_entries[1].get("size") == 0,
              "filesystem stats mishandled a directory")
        check(stats_entries[2].get("error", {}).get("code") == "invalid_path",
              "filesystem stats did not flag a relative path")
        check(stats_entries[3].get("error", {}).get("code") == "not_found",
              "filesystem stats did not flag a missing path")
        check(request(port, "GET", "/__zhapp/fs/v1/stats",
                      headers=list_headers)[0] == 405,
              "filesystem stats accepted a non-POST method")
        oversize = json.dumps({"paths": ["C:\\x"] * 1025}).encode("utf-8")
        check(request(port, "POST", "/__zhapp/fs/v1/stats", body=oversize,
                      headers=list_headers)[0] == 413,
              "filesystem stats accepted more than 1024 paths")
    finally:
        stop_process(process, "run_gateway_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_gateway_preamble_test(executable, archive_path, workdir,
                              file_manager=False):
    """Characterize the gateway request preamble and error mapping.

    Phase 1 refactors this surface into helpers without changing behavior:
    every status, code, and message asserted here must survive verbatim.
    """
    ready_path = os.path.join(workdir, "preamble-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        put = dict(auth)
        put["Content-Type"] = "application/json"

        def check_error(label, status, body, want_status, want_code,
                        want_message):
            check(status == want_status,
                  "%s status was %s" % (label, status))
            error = json.loads(body.decode("utf-8"))["error"]
            check(error["code"] == want_code and
                  error["message"] == want_message,
                  "%s error was %r" % (label, body))

        def check_method(label, method, target, body, want_message):
            status, headers, data = request(
                port, method, target, body=body, headers=auth)
            check_error(label, status, data, 405, "method_not_allowed",
                        want_message)

        # Wrong method on every preamble group, with verbatim messages.
        check_method("read", "GET", "/__zhapp/fs/v1/read", None,
                     "Use POST for file reads.")
        check_method("open", "GET", "/__zhapp/fs/v1/open", None,
                     "Use POST for native dialog requests.")
        check_method("folder", "GET", "/__zhapp/fs/v1/folder", None,
                     "Use POST for native dialog requests.")
        check_method("list", "GET", "/__zhapp/fs/v1/list", None,
                     "Use POST for file listings.")
        check_method("stats", "GET", "/__zhapp/fs/v1/stats", None,
                     "Use POST for file stats.")
        check_method("mkdir", "GET", "/__zhapp/fs/v1/mkdir", None,
                     "Use POST for directory creation.")
        check_method("move", "GET", "/__zhapp/fs/v1/move", None,
                     "Use POST for filesystem mutations.")
        check_method("copy", "GET", "/__zhapp/fs/v1/copy", None,
                     "Use POST for filesystem mutations.")
        check_method("recycle", "GET", "/__zhapp/fs/v1/recycle", None,
                     "Use POST for filesystem mutations.")
        check_method("write", "POST", "/__zhapp/fs/v1/write", b"x",
                     "Use PUT for file writes.")
        check_method("save", "POST", "/__zhapp/fs/v1/save", b"x",
                     "Use PUT for native file saves.")
        if file_manager:
            check_method("drives", "POST", "/__zhapp/fs/v1/drives", b"",
                         "Use GET for drive discovery.")
            check_method("host", "POST", "/__zhapp/fs/v1/host", b"",
                         "Use GET for host directories.")
            check_method("bin", "POST", "/__zhapp/fs/v1/bin", b"",
                         "Use GET for Recycle Bin listings.")
            for route in ("restore", "empty-bin", "delete"):
                check_method(route, "GET", "/__zhapp/fs/v1/" + route, None,
                             "Use POST for Recycle Bin and delete operations.")
            for route in ("shell-open", "reveal", "verbs", "shell-exec",
                          "process"):
                check_method(route, "GET", "/__zhapp/fs/v1/" + route, None,
                             "Use POST for shell and process operations.")

        # A JSON body over MAX_JSON_BYTES (262144) but under
        # MAX_DEFAULT_WRITE is rejected before it is read.
        oversize = b'{"path":"' + b"x" * 300000 + b'"}'
        status, headers, data = request(
            port, "POST", "/__zhapp/fs/v1/mkdir", body=oversize, headers=put)
        check_error("oversize JSON", status, data, 413, "body_limit",
                    "The JSON request is too large.")

        # A body that cannot be fully received: declare 100 bytes, send 8,
        # then half-close. The dialog group answers with its own message.
        def partial_body(target):
            connection = socket.create_connection(("127.0.0.1", port),
                                                  timeout=5)
            try:
                connection.sendall(
                    ("POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Content-Type: application/json\r\n"
                     "Content-Length: 100\r\nConnection: close\r\n\r\n" %
                     (target, token)).encode("ascii") + b'{"path":')
                connection.shutdown(socket.SHUT_WR)
                reply = b""
                while True:
                    chunk = connection.recv(4096)
                    if not chunk:
                        break
                    reply += chunk
                return reply
            finally:
                connection.close()

        for target, want_message in (
                ("/__zhapp/fs/v1/read", "A JSON request body is required."),
                ("/__zhapp/fs/v1/open", "A JSON dialog request is required."),
                ("/__zhapp/fs/v1/mkdir", "A JSON request body is required.")):
            reply = partial_body(target)
            head, _, reply_body = reply.partition(b"\r\n\r\n")
            check(head.split(b" ", 2)[1] == b"400",
                  "partial body to %s was not rejected: %r" % (target, head))
            check_error("partial body to " + target, 400, reply_body, 400,
                        "invalid_body", want_message)

        # Every error mapping except cross_volume (this machine has a
        # single volume, so no live move can span volumes).
        status, headers, data = request(
            port, "POST", "/__zhapp/fs/v1/read",
            body=json.dumps(
                {"path": os.path.join(workdir, "no-such-file")}).encode(),
            headers=put)
        check_error("read missing", status, data, 404, "not_found",
                    "The file was not found.")

        existing = os.path.join(workdir, "preamble-existing")
        os.mkdir(existing)
        status, headers, data = request(
            port, "POST", "/__zhapp/fs/v1/mkdir",
            body=json.dumps({"path": existing}).encode(), headers=put)
        check_error("mkdir existing", status, data, 409, "destination_exists",
                    "The destination path already exists.")

        status, headers, data = request(
            port, "POST", "/__zhapp/fs/v1/mkdir",
            body=json.dumps(
                {"path": os.path.join(workdir, "bad?name")}).encode(),
            headers=put)
        check_error("mkdir invalid name", status, data, 400, "invalid_path",
                    "The path is invalid.")

        move_source = os.path.join(workdir, "preamble-move-src.txt")
        move_destination = os.path.join(workdir, "preamble-move-dst.txt")
        with open(move_source, "wb") as stream:
            stream.write(b"source")
        with open(move_destination, "wb") as stream:
            stream.write(b"destination")
        os.chmod(move_destination, 0o444)
        try:
            status, headers, data = request(
                port, "POST", "/__zhapp/fs/v1/move",
                body=json.dumps({"source": move_source,
                                 "destination": move_destination,
                                 "overwrite": True}).encode(),
                headers=put)
        finally:
            os.chmod(move_destination, 0o666)
        check_error("move onto readonly", status, data, 403, "access_denied",
                    "Access to the file was denied.")

        if file_manager:
            # CreateProcess on a non-executable fails with an unmapped
            # error, exercising the default branch.
            not_executable = os.path.join(workdir, "preamble-not-exe.txt")
            with open(not_executable, "wb") as stream:
                stream.write(b"not a program")
            status, headers, data = request(
                port, "POST", "/__zhapp/fs/v1/process",
                body=json.dumps(
                    {"commandLine": '"%s"' % not_executable}).encode(),
                headers=put)
            check_error("process non-executable", status, data, 500,
                        "io_error", "The filesystem operation failed.")

        # The server is still alive after the rejection battery.
        status, headers, data = request(
            port, "POST", "/__zhapp/fs/v1/mkdir",
            body=json.dumps(
                {"path": os.path.join(workdir, "preamble-alive")}).encode(),
            headers=put)
        check(status == 200, "server did not survive the preamble battery")
    finally:
        stop_process(process, "run_gateway_preamble_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def _parse_ndjson_records(body):
    records = []
    for line in body.decode("utf-8").splitlines():
        if line.strip():
            records.append(json.loads(line))
    return records


def _mutation_end(body, operation):
    """Split a copy/delete NDJSON stream into (warnings, end).

    Rejects a missing end record, an error record, a malformed warning,
    and a skipped count that disagrees with the warning count. Progress
    records are timing-dependent: their shape is validated but their
    presence is never required.
    """
    records = _parse_ndjson_records(body)
    check(records and records[-1].get("type") == "end",
          "mutation stream omitted its end record: %r" % (body[:200],))
    end = records[-1]
    check(end.get("operation") == operation,
          "mutation end misreported its operation: %r" % (end,))
    for key in ("entries", "skipped", "bytes"):
        check(isinstance(end.get(key), int) and end[key] >= 0,
              "mutation end has a bad %s: %r" % (key, end))
    warnings = []
    for entry in records[:-1]:
        kind = entry.get("type")
        if kind == "progress":
            check(isinstance(entry.get("entries"), int) and
                  isinstance(entry.get("bytes"), int),
                  "malformed progress record: %r" % (entry,))
        elif kind == "warning":
            check(isinstance(entry.get("code"), str) and entry["code"] and
                  isinstance(entry.get("path"), str) and entry["path"],
                  "malformed warning record: %r" % (entry,))
            warnings.append(entry)
        else:
            raise AssertionError("unexpected mutation record: %r" % (entry,))
    check(end["skipped"] == len(warnings),
          "end skipped %d disagrees with %d warnings" %
          (end["skipped"], len(warnings)))
    return warnings, end


def run_list_streaming_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "streaming-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        headers = {"Authorization": "Bearer " + token_from_url(launch_url),
                   "Content-Type": "application/json"}

        # A large listing streams every match instead of failing past a cap.
        big = os.path.join(workdir, "streaming-big")
        os.mkdir(big)
        expected = ["stream-%04d.txt" % number for number in range(4500)]
        for name in expected:
            open(os.path.join(big, name), "wb").close()
        status, response_headers, body = request(
            port, "POST", "/__zhapp/fs/v1/list",
            body=json.dumps({"directory": big, "glob": "*"}).encode("utf-8"),
            headers=headers)
        check(status == 200, "large streaming list status was %s" % status)
        check("content-length" not in response_headers,
              "streaming list must not send Content-Length")
        records = _parse_ndjson_records(body)
        check(records and records[-1].get("type") == "end" and
              records[-1].get("count") == 4500,
              "streaming list omitted/miscounted its end record")
        matches = records[:-1]
        check(len(matches) == 4500, "streaming list dropped matches")
        check(sorted(entry["name"] for entry in matches) == expected,
              "streaming list lost/renamed entries")
        check(all(entry.get("kind") == "file" for entry in matches),
              "streaming list misreported entry kinds")

        # A missing or non-directory root keeps a real pre-stream status.
        for target in (os.path.join(workdir, "no-such-directory"),
                       os.path.join(big, expected[0])):
            status, response_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                body=json.dumps({"directory": target}).encode("utf-8"),
                headers=headers)
            check(status == 404,
                  "non-directory list root was not rejected: %s" % target)

        # A walk that cannot continue ends with an error record, not an end
        # record.  A lone-surrogate filename is the deterministic trigger:
        # NTFS stores it, but strict UTF-8 encoding fails, so the walk
        # aborts before emitting anything else.
        errdir = os.path.join(workdir, "unencodable")
        os.mkdir(errdir)
        surrogate = os.path.join(errdir, "surrogate-\ud800-name.txt")
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateFileW.restype = ctypes.c_void_p
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        created = kernel32.CreateFileW(surrogate, 0x40000000, 7, None, 2,
                                       0x80, None)
        check(created not in (0, (1 << 64) - 1),
              "could not create the undecodable fixture")
        kernel32.CloseHandle(created)
        try:
            status, response_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                body=json.dumps({"directory": errdir}).encode("utf-8"),
                headers=headers)
            check(status == 200, "error-record list status was %s" % status)
            records = _parse_ndjson_records(body)
            check(len(records) == 1 and records[0].get("type") == "error",
                  "aborted walk did not end with a lone error record")
            check(records[0].get("code") == "encoding_error",
                  "aborted walk reported the wrong error code: %r" %
                  records[0].get("code"))
        finally:
            check(kernel32.DeleteFileW(surrogate),
                  "could not remove the undecodable fixture")
    finally:
        stop_process(process, "run_list_streaming_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_list_warning_test(executable, archive_path, workdir):
    parent = os.path.join(workdir, "warn-parent")
    os.mkdir(parent)
    with open(os.path.join(parent, "visible.txt"), "wb") as stream:
        stream.write(b"visible")
    denied = os.path.join(parent, "denied")
    os.mkdir(denied)
    with open(os.path.join(denied, "hidden.txt"), "wb") as stream:
        stream.write(b"hidden")
    # Deny list-directory only: attributes stay readable, so the listing
    # reaches the walk and reports the skip as a warning instead of
    # failing, and icacls can still restore access afterwards.
    domain = os.environ.get("USERDOMAIN", "")
    user = os.environ.get("USERNAME", "")
    account = "%s\\%s" % (domain, user) if domain else user
    check(account.strip("\\"), "cannot deny access without a logon name")
    denied_acl = subprocess.run(
        ["icacls", denied, "/deny", account + ":(RD)"],
        capture_output=True)
    check(denied_acl.returncode == 0,
          "icacls could not deny directory listing: %r" %
          denied_acl.stderr.decode("utf-8", "replace"))
    ready_path = os.path.join(workdir, "warning-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        headers = {"Authorization": "Bearer " + token_from_url(launch_url),
                   "Content-Type": "application/json"}
        # A denied subfolder is skipped with a warning; the walk carries on
        # and the end count excludes the warning.
        status, response_headers, body = request(
            port, "POST", "/__zhapp/fs/v1/list",
            body=json.dumps({"directory": parent, "glob": "**",
                             "recursive": True,
                             "includeDirectories": True}).encode("utf-8"),
            headers=headers)
        check(status == 200, "warning list status was %s" % status)
        records = _parse_ndjson_records(body)
        check(records and records[-1].get("type") == "end",
              "warned walk omitted its end record")
        warnings = [entry for entry in records
                    if entry.get("type") == "warning"]
        check(len(warnings) == 1,
              "warned walk reported %d warnings" % len(warnings))
        check(warnings[0].get("code") == "access_denied",
              "warning code was %r" % warnings[0].get("code"))
        check(os.path.normcase(warnings[0].get("path", "")) ==
              os.path.normcase(denied),
              "warning named the wrong folder: %r" % warnings[0].get("path"))
        check(records[-1].get("count") == 2,
              "end count must exclude warnings")
        check(not any(entry.get("name") == "hidden.txt" for entry in records),
              "denied folder contents leaked into the listing")
        # Listing the denied folder directly reports the same skip: its
        # attributes read, but the walk cannot enter it.
        status, response_headers, body = request(
            port, "POST", "/__zhapp/fs/v1/list",
            body=json.dumps({"directory": denied}).encode("utf-8"),
            headers=headers)
        check(status == 200,
              "direct list of a denied directory status was %s" % status)
        records = _parse_ndjson_records(body)
        check(len(records) == 2 and records[0].get("type") == "warning" and
              records[1] == {"type": "end", "count": 0},
              "direct list of a denied directory misreported the skip")
    finally:
        stop_process(process, "run_list_warning_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)
        restored = subprocess.run(
            ["icacls", denied, "/remove:d", account],
            capture_output=True)
        check(restored.returncode == 0,
              "icacls could not restore directory access: %r" %
              restored.stderr.decode("utf-8", "replace"))


def run_copy_streaming_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "copy-streaming-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        headers = {"Authorization": "Bearer " + token_from_url(launch_url),
                   "Content-Type": "application/json"}

        def copy(source, destination, overwrite=False):
            payload = {"source": source, "destination": destination}
            if overwrite:
                payload["overwrite"] = True
            return request(port, "POST", "/__zhapp/fs/v1/copy",
                           body=json.dumps(payload).encode("utf-8"),
                           headers=headers)

        # A large copy streams every entry instead of failing past a cap.
        big = os.path.join(workdir, "copy-big")
        os.mkdir(big)
        for number in range(4500):
            open(os.path.join(big, "copy-%04d.txt" % number), "wb").close()
        status, response_headers, body = copy(big, big + "-copy")
        check(status == 200, "large copy status was %s" % status)
        check("content-length" not in response_headers,
              "streaming copy must not send Content-Length")
        big_warnings, big_end = _mutation_end(body, "copy")
        check(big_end["entries"] == 4501 and big_end["skipped"] == 0 and
              big_end["bytes"] == 0 and not big_warnings,
              "large copy misreported its end record: %r" % (big_end,))
        check(len(os.listdir(big + "-copy")) == 4500,
              "large copy dropped entries")

        # A deep copy (past the retired 128-level cap) completes uncapped.
        deep = os.path.join(workdir, "copy-deep")
        leaf = deep
        for number in range(150):
            leaf = os.path.join(leaf, "d%03d" % number)
        os.makedirs(leaf)
        with open(os.path.join(leaf, "leaf.txt"), "wb") as stream:
            stream.write(b"leaf")
        status, response_headers, body = copy(deep, deep + "-copy")
        check(status == 200, "deep copy status was %s" % status)
        deep_warnings, deep_end = _mutation_end(body, "copy")
        check(deep_end["entries"] == 152 and deep_end["skipped"] == 0 and
              deep_end["bytes"] == len(b"leaf") and not deep_warnings,
              "deep copy misreported its end record: %r" % (deep_end,))
        dest_leaf = deep + "-copy"
        for number in range(150):
            dest_leaf = os.path.join(dest_leaf, "d%03d" % number)
        with open(os.path.join(dest_leaf, "leaf.txt"), "rb") as stream:
            check(stream.read() == b"leaf", "deep copy lost the leaf bytes")

        # A reparse point inside the tree warns once and is not recreated.
        tree = os.path.join(workdir, "copy-tree")
        os.makedirs(os.path.join(tree, "sub"))
        with open(os.path.join(tree, "a.txt"), "wb") as stream:
            stream.write(b"0123456789")
        target = os.path.join(workdir, "copy-junction-target")
        os.mkdir(target)
        link = os.path.join(tree, "sub", "jlink")
        linked = subprocess.run(
            ["cmd", "/c", "mklink", "/J", link, target],
            capture_output=True)
        check(linked.returncode == 0,
              "could not create the junction fixture: %r" %
              linked.stderr.decode("utf-8", "replace"))
        try:
            status, response_headers, body = copy(tree, tree + "-copy")
            check(status == 200, "copy with a junction status was %s" % status)
            link_warnings, link_end = _mutation_end(body, "copy")
            check(len(link_warnings) == 1 and
                  link_warnings[0]["code"] == "reparse_point_skipped" and
                  os.path.normcase(link_warnings[0]["path"]) ==
                  os.path.normcase(link),
                  "junction copy misreported its skip: %r" % (link_warnings,))
            check(link_end["entries"] == 3 and link_end["skipped"] == 1 and
                  link_end["bytes"] == 10,
                  "junction copy misreported its end record: %r" % (link_end,))
            check(not os.path.exists(
                os.path.join(tree + "-copy", "sub", "jlink")),
                "copy recreated the junction at the destination")
        finally:
            os.rmdir(link)

        # A reparse-point source warns once and leaves no destination.
        root_link = os.path.join(workdir, "copy-junction-root")
        linked = subprocess.run(
            ["cmd", "/c", "mklink", "/J", root_link, target],
            capture_output=True)
        check(linked.returncode == 0,
              "could not create the junction fixture: %r" %
              linked.stderr.decode("utf-8", "replace"))
        try:
            missing = os.path.join(workdir, "copy-junction-dest")
            status, response_headers, body = copy(root_link, missing)
            check(status == 200,
                  "reparse-source copy status was %s: %r" % (status, body))
            root_warnings, root_end = _mutation_end(body, "copy")
            check(len(root_warnings) == 1 and
                  root_warnings[0]["code"] == "reparse_point_skipped" and
                  root_end["entries"] == 0 and root_end["skipped"] == 1 and
                  root_end["bytes"] == 0,
                  "reparse-source copy misreported its skip: %r" % (body,))
            check(not os.path.exists(missing),
                  "skipped reparse copy created a destination")
        finally:
            os.rmdir(root_link)

        # A nested type conflict warns per entry instead of aborting.
        conflict = os.path.join(workdir, "copy-conflict")
        os.makedirs(os.path.join(conflict, "sub"))
        with open(os.path.join(conflict, "keep.txt"), "wb") as stream:
            stream.write(b"keepme")
        with open(os.path.join(conflict, "sub", "leaf.txt"), "wb") as stream:
            stream.write(b"leaf")
        conflict_dest = os.path.join(workdir, "copy-conflict-dest")
        os.mkdir(conflict_dest)
        os.mkdir(os.path.join(conflict_dest, "keep.txt"))
        with open(os.path.join(conflict_dest, "sub"), "wb") as stream:
            stream.write(b"blocker")
        status, response_headers, body = copy(conflict, conflict_dest,
                                              overwrite=True)
        check(status == 200,
              "conflict copy status was %s: %r" % (status, body))
        conflict_warnings, conflict_end = _mutation_end(body, "copy")
        check(len(conflict_warnings) == 2 and
              all(entry["code"] == "destination_exists"
                  for entry in conflict_warnings),
              "conflict copy misreported its skips: %r" %
              (conflict_warnings,))
        check(conflict_end["entries"] == 1 and conflict_end["skipped"] == 2 and
              conflict_end["bytes"] == 0,
              "conflict copy misreported its end record: %r" % (conflict_end,))

        # Paths past 260 characters copy through the long-path form.
        longdir = os.path.join(workdir, "L" * 200)
        os.mkdir(longdir)
        longfile = os.path.join(longdir, "M" * 100 + ".txt")
        with open(longfile, "wb") as stream:
            stream.write(b"long")
        check(len(longfile) > 260, "long-path fixture was too short")
        status, response_headers, body = copy(longfile, longfile + ".bak")
        check(status == 200,
              "long-path copy status was %s: %r" % (status, body))
        long_warnings, long_end = _mutation_end(body, "copy")
        check(long_end["entries"] == 1 and long_end["skipped"] == 0 and
              long_end["bytes"] == len(b"long") and not long_warnings,
              "long-path copy misreported its end record: %r" % (long_end,))
        with open(longfile + ".bak", "rb") as stream:
            check(stream.read() == b"long", "long-path copy changed the bytes")
    finally:
        stop_process(process, "run_copy_streaming_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def _recycle_nuke_key_for_root(root):
    """Registry path of the per-volume Recycle Bin settings, or None."""
    kernel32 = ctypes.WinDLL("kernel32")
    volume = ctypes.create_unicode_buffer(64)
    if not kernel32.GetVolumeNameForVolumeMountPointW(root, volume, 64):
        return None
    name = volume.value
    if len(name) < 8 or not name.startswith("\\\\?\\") or \
            not name.endswith("\\"):
        return None
    return ("Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\BitBucket\\" +
            name[4:-1])


def run_recycle_bin_test(executable, archive_path, workdir):
    if winreg is None:
        print("SKIP recycle-bin: the no-bin refusal needs the Windows registry")
        return
    key_path = _recycle_nuke_key_for_root(
        os.path.splitdrive(os.path.abspath(workdir))[0] + "\\")
    check(key_path is not None, "could not resolve the test volume identity")
    try:
        key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path)
        existed = True
        try:
            prior, _type = winreg.QueryValueEx(key, "NukeOnDelete")
        except OSError:
            prior = None
        winreg.CloseKey(key)
    except OSError:
        existed = False
        prior = None

    def restore_setting():
        try:
            if prior is None:
                try:
                    key = winreg.OpenKey(winreg.HKEY_CURRENT_USER, key_path, 0,
                                         winreg.KEY_SET_VALUE)
                except OSError:
                    return
                try:
                    winreg.DeleteValue(key, "NukeOnDelete")
                except OSError:
                    pass
                winreg.CloseKey(key)
                if not existed:
                    try:
                        winreg.DeleteKey(winreg.HKEY_CURRENT_USER, key_path)
                    except OSError:
                        pass
            else:
                key = winreg.CreateKey(winreg.HKEY_CURRENT_USER, key_path)
                winreg.SetValueEx(key, "NukeOnDelete", 0, winreg.REG_DWORD,
                                  prior)
                winreg.CloseKey(key)
        except OSError as error:
            raise HarnessError("could not restore NukeOnDelete: %s" % error)

    # Disabling the bin for the test volume is the deterministic stand-in
    # for a volume with no Recycle Bin; no network share is needed.
    key = winreg.CreateKey(winreg.HKEY_CURRENT_USER, key_path)
    winreg.SetValueEx(key, "NukeOnDelete", 0, winreg.REG_DWORD, 1)
    winreg.CloseKey(key)
    ready_path = os.path.join(workdir, "recycle-bin-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        headers = {"Authorization": "Bearer " + token_from_url(launch_url),
                   "Content-Type": "application/json"}
        victim = os.path.join(workdir, "nobin-victim.txt")
        with open(victim, "wb") as stream:
            stream.write(b"must not vanish")
        status, response_headers, body = request(
            port, "POST", "/__zhapp/fs/v1/recycle",
            body=json.dumps({"paths": [victim]}).encode("utf-8"),
            headers=headers)
        check(status == 409,
              "recycle without a bin was not refused: %s %r" % (status, body))
        check(json.loads(body.decode("utf-8"))["error"]["code"] == "no_recycle_bin",
              "recycle without a bin reported the wrong error: %r" % body)
        check(os.path.isfile(victim),
              "a refused recycle must leave the file in place")
        restore_setting()
        status, response_headers, body = request(
            port, "POST", "/__zhapp/fs/v1/recycle",
            body=json.dumps({"paths": [victim]}).encode("utf-8"),
            headers=headers)
        check(status == 200 and not os.path.exists(victim),
              "recycle after restoring the bin setting failed: %s %r" %
              (status, body))
        # NOTE: SUBST drives stay 403 here (GetVolumePathNameW fails on
        # them, so no fixed-volume grant validates).  That predates the
        # pre-check; in file-manager builds the all-drives scope covers
        # SUBST paths but the pre-check refuses them, because the shell
        # keys bins by drive letter and recycling there would permanently
        # delete (proven live by recycle_subst).
    finally:
        restore_setting()
        stop_process(process, "run_recycle_bin_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_flag_routes_absent_test(executable, archive_path, workdir):
    """Base builds answer 404 on every file-manager-only route."""
    ready_path = os.path.join(workdir, "absent-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        put = dict(auth)
        put["Content-Type"] = "application/json"
        for target in ("/__zhapp/fs/v1/drives", "/__zhapp/fs/v1/bin",
                       "/__zhapp/fs/v1/host"):
            status, headers, body = request(port, "GET", target, headers=auth)
            check(status == 404,
                  "base build exposed %s: %s" % (target, status))
        for route in ("restore", "empty-bin", "shell-open", "reveal", "verbs",
                      "shell-exec", "process"):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/" + route, body=b"{}",
                headers=put)
            check(status == 404,
                  "base build exposed /%s: %s" % (route, status))
        # Absent, not merely method-gated: a wrong method 404s too.
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/drives", body=b"", headers=auth)
        check(status == 404, "base build exposed drives to POST: %s" % status)
        # (delete is covered by the gateway step.)
    finally:
        stop_process(process, "run_flag_routes_absent_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_drives_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "drives-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        check(request(port, "GET", "/__zhapp/fs/v1/drives")[0] == 401,
              "drives accepted a missing token")
        check(request(port, "GET", "/__zhapp/fs/v1/drives",
                      headers={"Authorization": "Bearer [REDACTED]"})[0] == 401,
              "drives accepted an invalid token")
        check(request(port, "POST", "/__zhapp/fs/v1/drives", body=b"",
                      headers=auth)[0] == 405,
              "drives accepted a non-GET method")
        status, headers, body = request(
            port, "GET", "/__zhapp/fs/v1/drives", headers=auth)
        check(status == 200, "drives status was %s: %r" % (status, body))
        check(headers.get("content-type", "").startswith("application/json"),
              "drives did not return JSON")
        drives = json.loads(body.decode("utf-8"))
        check(isinstance(drives, list) and drives,
              "drives did not return a non-empty array")
        for drive in drives:
            check(set(drive) == {"path", "type", "label", "filesystem",
                                 "free", "total", "serial", "isSystem"},
                  "drive record had the wrong keys: %r" % sorted(drive))
            check(os.path.isabs(drive["path"]),
                  "drive path was not absolute: %r" % drive["path"])
            check(drive["type"] in ("unknown", "no_root", "removable",
                                    "fixed", "remote", "cdrom", "ramdisk"),
                  "drive type was %r" % drive["type"])
            for key in ("label", "filesystem"):
                check(drive[key] is None or isinstance(drive[key], str),
                      "drive %s was %r" % (key, drive[key]))
            for key in ("free", "total", "serial"):
                check(drive[key] is None or
                      (isinstance(drive[key], int) and drive[key] >= 0),
                      "drive %s was %r" % (key, drive[key]))
            check(isinstance(drive["isSystem"], bool),
                  "drive isSystem was %r" % drive["isSystem"])
            if drive["free"] is not None and drive["total"] is not None:
                check(drive["free"] <= drive["total"],
                      "drive reported more free than total space")
        system = [drive for drive in drives if drive["isSystem"]]
        check(len(system) == 1,
              "exactly one drive must be the system volume")
        check(os.path.normcase(system[0]["path"]) ==
              os.path.normcase(os.environ["SystemDrive"] + "\\"),
              "system drive was %r" % system[0]["path"])
        fixed = [drive for drive in drives
                 if drive["type"] == "fixed" and drive["total"]]
        check(fixed, "no fixed volume reported capacity")
    finally:
        stop_process(process, "run_drives_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_host_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "host-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        check(request(port, "GET", "/__zhapp/fs/v1/host")[0] == 401,
              "host accepted a missing token")
        check(request(port, "GET", "/__zhapp/fs/v1/host",
                      headers={"Authorization": "Bearer [REDACTED]"})[0] == 401,
              "host accepted an invalid token")
        check(request(port, "POST", "/__zhapp/fs/v1/host", body=b"",
                      headers=auth)[0] == 405,
              "host accepted a non-GET method")
        status, headers, body = request(
            port, "GET", "/__zhapp/fs/v1/host", headers=auth)
        check(status == 200, "host status was %s: %r" % (status, body))
        check(headers.get("content-type", "").startswith("application/json"),
              "host did not return JSON")
        result = json.loads(body.decode("utf-8"))
        check(set(result) == {"cwd", "exeDir", "temp", "profileDir",
                              "desktopDir", "documentsDir", "downloadsDir",
                              "musicDir", "picturesDir", "videosDir",
                              "user", "userSid",
                              "isAdmin", "elevated", "integrity"},
              "host record had the wrong keys: %r" % sorted(result))
        check(os.path.normcase(result["cwd"]) == os.path.normcase(workdir),
              "host cwd was %r, launched from %r" % (result["cwd"], workdir))
        check(os.path.normcase(os.path.normpath(result["exeDir"])) ==
              os.path.normcase(os.path.normpath(
                  os.path.dirname(os.path.abspath(executable)))),
              "host exeDir was %r" % result["exeDir"])
        check(os.path.isabs(result["temp"]) and os.path.isdir(result["temp"]),
              "host temp was not a live directory: %r" % result["temp"])
        check(isinstance(result["user"], str) and "\\" in result["user"],
              "host user was %r" % result["user"])
        check(isinstance(result["userSid"], str) and
              result["userSid"].startswith("S-1-"),
              "host userSid was %r" % result["userSid"])
        check(isinstance(result["isAdmin"], bool) and
              isinstance(result["elevated"], bool),
              "host admin flags were not booleans")
        check(not result["elevated"] or result["isAdmin"],
              "host claimed elevated without admin rights")
        check(result["integrity"] in ("untrusted", "low", "medium",
                                      "medium-plus", "high", "system",
                                      "protected", "unknown"),
              "host integrity was %r" % result["integrity"])
        for field in ("profileDir", "desktopDir", "documentsDir",
                      "downloadsDir", "musicDir", "picturesDir",
                      "videosDir"):
            value = result[field]
            check(value is None or
                  (isinstance(value, str) and value and
                   os.path.isabs(value) and
                   not value.startswith("\\\\?\\") and
                   (len(value) <= 3 or not value.endswith("\\")) and
                   os.path.isdir(value)),
                  "host %s was %r" % (field, value))
        userprofile = os.environ.get("USERPROFILE", "")
        if userprofile:
            check(result["profileDir"] is not None and
                  os.path.normcase(os.path.normpath(result["profileDir"])) ==
                  os.path.normcase(os.path.normpath(userprofile)),
                  "host profileDir was %r, USERPROFILE is %r" %
                  (result["profileDir"], userprofile))
    finally:
        stop_process(process, "run_host_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)

    # Bearer-only: with every grant denied, host metadata still answers.
    denied_path = os.path.join(workdir, "host-denied-ready-%d.txt" % os.getpid())
    denied_env = os.environ.copy()
    denied_env.pop("ZHAPP_TEST_AUTO_GRANT", None)
    denied_env["ZHAPP_TEST_AUTO_DENY"] = "1"
    denied = subprocess.Popen(
        [executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", denied_path, "--idle-timeout", "120"],
        cwd=workdir, env=denied_env,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        denied_url = wait_for_ready(denied_path, denied)
        status, headers, body = request(
            split_url(denied_url), "GET", "/__zhapp/fs/v1/host",
            headers={"Authorization": "Bearer " + token_from_url(denied_url)})
        check(status == 200,
              "host required a filesystem grant: %s %r" % (status, body))
        denied_result = json.loads(body.decode("utf-8"))
        check(set(denied_result) == set(result),
              "denied host record had different keys: %r" %
              sorted(denied_result))
    finally:
        stop_process(denied, "run_host_test denied")
        if os.path.exists(denied_path):
            os.unlink(denied_path)


def run_permissions_test(executable, archive_path, workdir,
                         file_manager=False):
    """Owner identity and probe-based access on stats success records."""
    ready_path = os.path.join(workdir, "permissions-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        put = dict(auth)
        put["Content-Type"] = "application/json"
        domain = os.environ.get("USERDOMAIN", "")
        user = os.environ.get("USERNAME", "")
        account = "%s\\%s" % (domain, user) if domain else user
        check(account.strip("\\"), "cannot deny access without a logon name")

        def stats(paths):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/stats",
                body=json.dumps({"paths": paths}).encode("utf-8"),
                headers=put)
            check(status == 200, "permissions stats status was %s" % status)
            records = _parse_ndjson_records(body)
            check(records and records[-1].get("type") == "end" and
                  records[-1].get("count") == len(paths),
                  "permissions stats miscounted its end record")
            return records[:-1]

        def deny(path, mask):
            denied = subprocess.run(
                ["icacls", path, "/deny", account + ":" + mask],
                capture_output=True)
            check(denied.returncode == 0,
                  "icacls could not deny %s: %r" %
                  (mask, denied.stderr.decode("utf-8", "replace")))

        def allow(path):
            restored = subprocess.run(
                ["icacls", path, "/remove:d", account],
                capture_output=True)
            check(restored.returncode == 0,
                  "icacls could not restore access: %r" %
                  restored.stderr.decode("utf-8", "replace"))

        # Own file: owner resolves, every probe passes.
        owned = os.path.join(workdir, "permissions-owned.txt")
        with open(owned, "wb") as stream:
            stream.write(b"owned")
        entry = stats([owned])[0]
        check(entry.get("kind") == "file" and "error" not in entry,
              "own file did not stat cleanly: %r" % (entry,))
        check(isinstance(entry.get("owner"), str) and
              entry["owner"].startswith("S-1-"),
              "own file owner was %r" % entry.get("owner"))
        check(isinstance(entry.get("ownerName"), str) and
              "\\" in entry["ownerName"],
              "own file ownerName was %r" % entry.get("ownerName"))
        check(entry.get("access") == {"read": True, "write": True,
                                      "delete": True} and
              entry.get("locked") is False,
              "own file access was %r" % entry.get("access"))
        if file_manager:
            status, headers, body = request(
                port, "GET", "/__zhapp/fs/v1/host", headers=auth)
            check(status == 200, "permissions host lookup failed: %s" % status)
            check(json.loads(body.decode("utf-8"))["userSid"] == entry["owner"],
                  "own file owner did not match the session user")
        else:
            check(entry["ownerName"].lower() == account.lower(),
                  "own file ownerName was %r, logon is %r" %
                  (entry["ownerName"], account))

        # Someone else's file, read-only fixture: cmd.exe is owned by
        # TrustedInstaller and unwritable, no ACL surgery needed.
        system_file = os.path.join(os.environ.get("SystemRoot", r"C:\Windows"),
                                   "System32", "cmd.exe")
        check(os.path.isfile(system_file),
              "system fixture is missing: %r" % system_file)
        other = stats([system_file])[0]
        check("error" not in other and isinstance(other.get("owner"), str),
              "system file did not stat cleanly: %r" % (other,))
        check(other["owner"] != entry["owner"],
              "system file owner did not differ from the logon user")
        check(other.get("access") == {"read": True, "write": False,
                                      "delete": False} and
              other.get("locked") is False,
              "system file access was %r" % other.get("access"))

        # Read-only attribute: writes fail, but delete access itself is not
        # blocked by the flag (deletion paths tolerate it), so the probe
        # reports delete True. Verified live against CreateFile semantics.
        readonly = os.path.join(workdir, "permissions-readonly.txt")
        with open(readonly, "wb") as stream:
            stream.write(b"readonly")
        os.chmod(readonly, 0o444)
        try:
            frozen = stats([readonly])[0]
        finally:
            os.chmod(readonly, 0o666)
        check(frozen.get("access") == {"read": True, "write": False,
                                       "delete": True} and
              frozen.get("locked") is False,
              "read-only file access was %r" % frozen.get("access"))

        # Explicit data-write deny: narrow (WD) fails only the write probe;
        # reads, deletes, owner, and the later restore are unaffected.
        denied_write = os.path.join(workdir, "permissions-deny-write.txt")
        with open(denied_write, "wb") as stream:
            stream.write(b"deny write")
        deny(denied_write, "(WD)")
        try:
            entry = stats([denied_write])[0]
        finally:
            allow(denied_write)
        check("error" not in entry and
              isinstance(entry.get("owner"), str) and
              entry.get("locked") is False and
              entry.get("access") == {"read": True, "write": False,
                                      "delete": True},
              "write-denied file access was %r" % entry.get("access"))

        # Explicit data-read deny: narrow (RD) fails only the read probe.
        denied_read = os.path.join(workdir, "permissions-deny-read.txt")
        with open(denied_read, "wb") as stream:
            stream.write(b"deny read")
        deny(denied_read, "(RD)")
        try:
            entry = stats([denied_read])[0]
        finally:
            allow(denied_read)
        check("error" not in entry and
              isinstance(entry.get("owner"), str) and
              entry.get("locked") is False and
              entry.get("access") == {"read": False, "write": True,
                                      "delete": True},
              "read-denied file access was %r" % entry.get("access"))

        # Delete denied on the file: icacls (D) denies Delete+Synchronize,
        # and every ordinary open needs Synchronize, so owner and all three
        # probes fail. (Deletion granted solely through the parent folder is
        # deliberately not credited: crediting it mis-reports locked files
        # as deletable.)
        holder = os.path.join(workdir, "permissions-delete-holder")
        os.mkdir(holder)
        child = os.path.join(holder, "child.txt")
        with open(child, "wb") as stream:
            stream.write(b"child")
        deny(child, "(D)")
        try:
            entry = stats([child])[0]
        finally:
            allow(child)
        check("error" not in entry and entry.get("owner") is None and
              entry.get("locked") is False and
              entry.get("access") == {"read": False, "write": False,
                                      "delete": False},
              "delete-denied file access was %r" % entry.get("access"))

        # A locked file cannot be opened for data: every probe reads False.
        # The owner stays readable (metadata opens bypass sharing locks).
        # Locks are signal, not bug.
        locked = os.path.join(workdir, "permissions-locked.txt")
        with open(locked, "wb") as stream:
            stream.write(b"locked")
        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateFileW.restype = ctypes.c_void_p
        kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
        handle = kernel32.CreateFileW(
            locked, 0x80000000, 0, None, 3, 0x80, None)
        check(handle not in (0, (1 << 64) - 1),
              "could not lock the fixture exclusively")
        try:
            entry = stats([locked])[0]
        finally:
            kernel32.CloseHandle(handle)
        check("error" not in entry and
              isinstance(entry.get("owner"), str) and
              entry.get("locked") is True and
              entry.get("access") == {"read": False, "write": False,
                                      "delete": False},
              "locked file did not read all-false: %r" % (entry,))

        # Directories probe too: list on an own dir passes.
        entry = stats([holder])[0]
        check(entry.get("kind") == "directory" and
              entry.get("access") == {"read": True, "write": True,
                                      "delete": True} and
              entry.get("locked") is False,
              "own directory access was %r" % entry.get("access"))

        # A list-denied directory (RD on a dir) still stats while its read
        # probe fails; writes, deletes, and owner are unaffected.
        nolist = os.path.join(workdir, "permissions-no-list")
        os.mkdir(nolist)
        with open(os.path.join(nolist, "hidden.txt"), "wb") as stream:
            stream.write(b"hidden")
        deny(nolist, "(RD)")
        try:
            entry = stats([nolist])[0]
        finally:
            allow(nolist)
        check("error" not in entry and
              isinstance(entry.get("owner"), str) and
              entry.get("locked") is False and
              entry.get("access") == {"read": False, "write": True,
                                      "delete": True},
              "list-denied directory access was %r" % entry.get("access"))

        # Error records stay exactly as today: no owner/access enrichment.
        entries = stats(["relative",
                         os.path.join(workdir, "no-such-file")])
        check(entries[0].get("error", {}).get("code") == "invalid_path" and
              entries[1].get("error", {}).get("code") == "not_found",
              "stats error records changed shape: %r" % (entries,))
        check(all("owner" not in entry and "access" not in entry and
                  "locked" not in entry
                  for entry in entries),
              "error records gained owner/access/locked: %r" % (entries,))

        # List output is untouched by the enrichment.
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/list",
            body=json.dumps({"directory": workdir,
                             "glob": "permissions-owned.txt"}).encode("utf-8"),
            headers=put)
        check(status == 200, "permissions list status was %s" % status)
        records = _parse_ndjson_records(body)
        check(len(records) == 2 and records[1].get("type") == "end",
              "permissions list misreported: %r" % (records,))
        check("owner" not in records[0] and "access" not in records[0] and
              "locked" not in records[0],
              "list records gained owner/access/locked: %r" % (records[0],))

        # Full batch at the cap: every record enriched, timing reported.
        started = time.time()
        entries = stats([owned] * 1024)
        elapsed = time.time() - started
        check(len(entries) == 1024 and
              all("owner" in entry and "access" in entry and
                  "locked" in entry
                  for entry in entries),
              "full batch dropped enrichment")
        print("permissions-1024: %.3fs for 1024 enriched stats" % elapsed)
    finally:
        stop_process(process, "run_permissions_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_capabilities_test(executable, workdir):
    tag = [0]

    def make_cap_archive():
        tag[0] += 1
        archive = os.path.join(workdir, "cap-%d-%d.zhapp" %
                               (os.getpid(), tag[0]))
        make_archive(archive, "<!doctype html><title>cap %d</title>" % tag[0])
        return archive

    def launch_on(archive, extra, environment):
        ready = archive + ".ready"
        command = [executable, archive, "--no-browser", "--port", "0",
                   "--ready-file", ready, "--idle-timeout", "120"] + extra
        process = subprocess.Popen(
            command, cwd=workdir, env=environment,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        url = wait_for_ready(ready, process)
        return process, ready, split_url(url), token_from_url(url)

    def teardown(process, ready, archive, context):
        stop_process(process, context)
        for path in (ready, archive):
            if os.path.exists(path):
                os.unlink(path)

    def clean_env():
        environment = os.environ.copy()
        environment.pop("ZHAPP_TEST_AUTO_GRANT", None)
        environment.pop("ZHAPP_TEST_AUTO_DENY", None)
        return environment

    def list_request(port, token, directory):
        headers = {"Authorization": "Bearer " + token,
                   "Content-Type": "application/json"}
        return request(port, "POST", "/__zhapp/fs/v1/list",
                       body=json.dumps({"directory": directory}).encode("utf-8"),
                       headers=headers)

    def write_request(port, token, target, payload):
        headers = {"Authorization": "Bearer " + token,
                   "Content-Type": "application/octet-stream",
                   "X-Zhapp-Path": base64.urlsafe_b64encode(
                       target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                   "X-Zhapp-Write-Mode": "replace"}
        return request(port, "PUT", "/__zhapp/fs/v1/write", body=payload,
                       headers=headers)

    def check_refused(port, token, method, target, body, headers, capability):
        status, response_headers, data = request(
            port, method, target, body=body, headers=headers)
        check(status == 403, "%s %s was not refused: %s" %
              (method, target, status))
        error = json.loads(data.decode("utf-8"))["error"]
        check(error["code"] == "permission_required",
              "refusal had the wrong code: %r" % data)
        check(error.get("capability") == capability,
              "403 did not name the %s capability: %r" % (capability, data))
        return error

    json_headers = lambda token: {"Authorization": "Bearer " + token,
                                  "Content-Type": "application/json"}

    # --allow r--: reads work, writes refuse with the capability named.
    archive = make_cap_archive()
    process = None
    ready = archive + ".ready"
    try:
        process, ready, port, token = launch_on(archive, ["--allow", "r--"],
                                                clean_env())
        check(list_request(port, token, workdir)[0] == 200,
              "--allow r-- could not list")
        check(request(port, "GET", "/__zhapp/fs/v1/drives",
                      headers={"Authorization": "Bearer " + token})[0] == 200,
              "--allow r-- could not read drives")
        target = os.path.join(workdir, "cap-read-write.txt")
        error = check_refused(port, token, "PUT", "/__zhapp/fs/v1/write",
                              b"no", {"Authorization": "Bearer " + token,
                                      "Content-Type": "application/octet-stream",
                                      "X-Zhapp-Path": base64.urlsafe_b64encode(
                                          target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                                      "X-Zhapp-Write-Mode": "replace"},
                              "write")
        check("change and delete files" in error["message"],
              "403 message did not use plain words: %r" % error["message"])
        check(not os.path.exists(target), "refused write created a file")
    finally:
        teardown(process, ready, archive, "run_capabilities_test read")

    # --allow rw-: reads and writes work.
    archive = make_cap_archive()
    process = None
    ready = archive + ".ready"
    try:
        process, ready, port, token = launch_on(archive, ["--allow", "rw-"],
                                                clean_env())
        target = os.path.join(workdir, "cap-write.txt")
        status, headers, body = write_request(port, token, target, b"yes")
        check(status == 200, "--allow rw- could not write: %s %r" %
              (status, body))
        check(list_request(port, token, workdir)[0] == 200,
              "--allow rw- could not list")
        check(request(port, "GET", "/__zhapp/fs/v1/drives",
                      headers={"Authorization": "Bearer " + token})[0] == 200,
              "--allow rw- could not read drives")
    finally:
        teardown(process, ready, archive, "run_capabilities_test write")

    # --allow r-x: reads work; writes refuse without prompting.
    archive = make_cap_archive()
    process = None
    ready = archive + ".ready"
    try:
        process, ready, port, token = launch_on(archive, ["--allow", "r-x"],
                                                clean_env())
        check(list_request(port, token, workdir)[0] == 200,
              "--allow r-x could not list")
        target = os.path.join(workdir, "cap-exec-write.txt")
        check_refused(port, token, "PUT", "/__zhapp/fs/v1/write", b"no",
                      {"Authorization": "Bearer " + token,
                       "Content-Type": "application/octet-stream",
                       "X-Zhapp-Path": base64.urlsafe_b64encode(
                           target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                       "X-Zhapp-Write-Mode": "replace"}, "write")
        check(not os.path.exists(target), "refused write created a file")
    finally:
        teardown(process, ready, archive, "run_capabilities_test exec")

    # Exactness: a lone write capability implies nothing else.
    archive = make_cap_archive()
    process = None
    ready = archive + ".ready"
    try:
        process, ready, port, token = launch_on(archive, ["--allow", "-w-"],
                                                clean_env())
        target = os.path.join(workdir, "cap-exact-write.txt")
        status, headers, body = write_request(port, token, target, b"yes")
        check(status == 200, "--allow -w- could not write: %s %r" %
              (status, body))
        check_refused(port, token, "POST", "/__zhapp/fs/v1/list",
                      json.dumps({"directory": workdir}).encode("utf-8"),
                      json_headers(token), "read")
    finally:
        teardown(process, ready, archive, "run_capabilities_test exact write")

    # Exactness: a lone exec capability implies nothing else.
    archive = make_cap_archive()
    process = None
    ready = archive + ".ready"
    try:
        process, ready, port, token = launch_on(archive, ["--allow", "--x"],
                                                clean_env())
        probe = os.path.join(workdir, "cap-exact-verbs.txt")
        with open(probe, "wb") as stream:
            stream.write(b"probe")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/verbs",
            body=json.dumps({"path": probe}).encode("utf-8"),
            headers=json_headers(token))
        check(status == 200, "--allow --x could not list verbs: %s %r" %
              (status, body))
        check_refused(port, token, "POST", "/__zhapp/fs/v1/list",
                      json.dumps({"directory": workdir}).encode("utf-8"),
                      json_headers(token), "read")
    finally:
        teardown(process, ready, archive, "run_capabilities_test exact exec")

    # No flags and no grant: reads and writes refuse, promptly, unnamed.
    archive = make_cap_archive()
    denied = clean_env()
    denied["ZHAPP_TEST_AUTO_DENY"] = "1"
    process = None
    ready = archive + ".ready"
    try:
        process, ready, port, token = launch_on(archive, [], denied)
        check_refused(port, token, "POST", "/__zhapp/fs/v1/list",
                      json.dumps({"directory": workdir}).encode("utf-8"),
                      json_headers(token), "read")
        target = os.path.join(workdir, "cap-deny-write.txt")
        check_refused(port, token, "PUT", "/__zhapp/fs/v1/write", b"no",
                      {"Authorization": "Bearer " + token,
                       "Content-Type": "application/octet-stream",
                       "X-Zhapp-Path": base64.urlsafe_b64encode(
                           target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                       "X-Zhapp-Write-Mode": "replace"}, "write")
    finally:
        teardown(process, ready, archive, "run_capabilities_test deny")

    # An exec-only manifest grants exec at startup; reads are implied and
    # the grant persists, while writes keep refusing.
    exec_archive = os.path.join(workdir, "cap-exec-%d.zhapp" % os.getpid())
    make_permission_archive(exec_archive, "exec-%d" % os.getpid(),
                            "exec=true\nscope=all_drives\n")
    granted = clean_env()
    granted["ZHAPP_TEST_AUTO_GRANT"] = "1"
    first = None
    second = None
    try:
        first, first_ready, port, token = launch_on(exec_archive, [], granted)
        check(list_request(port, token, workdir)[0] == 200,
              "startup exec grant did not imply read")
        stop_process(first, "run_capabilities_test exec manifest")
        first = None
        if os.path.exists(first_ready):
            os.unlink(first_ready)
        denied = clean_env()
        denied["ZHAPP_TEST_AUTO_DENY"] = "1"
        second, second_ready, port, token = launch_on(exec_archive, [], denied)
        check(list_request(port, token, workdir)[0] == 200,
              "persisted exec grant did not imply read")
        target = os.path.join(workdir, "cap-manifest-write.txt")
        check_refused(port, token, "PUT", "/__zhapp/fs/v1/write", b"no",
                      {"Authorization": "Bearer " + token,
                       "Content-Type": "application/octet-stream",
                       "X-Zhapp-Path": base64.urlsafe_b64encode(
                           target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                       "X-Zhapp-Write-Mode": "replace"}, "write")
    finally:
        stop_process(first, "run_capabilities_test exec manifest")
        stop_process(second, "run_capabilities_test exec manifest")
        for path in (exec_archive, exec_archive + ".ready"):
            if os.path.exists(path):
                os.unlink(path)

    # Read stays optional when another capability is declared.
    write_archive = os.path.join(workdir, "cap-write-%d.zhapp" % os.getpid())
    make_permission_archive(write_archive, "write-%d" % os.getpid(),
                            "write=true\nscope=content_folder\n")
    process = None
    ready = write_archive + ".ready"
    try:
        granted = clean_env()
        granted["ZHAPP_TEST_AUTO_GRANT"] = "1"
        process, ready, port, token = launch_on(write_archive, [], granted)
        target = os.path.join(workdir, "cap-manifest-ok.txt")
        status, headers, body = write_request(port, token, target, b"yes")
        check(status == 200, "write-only manifest could not write: %s %r" %
              (status, body))
        check(list_request(port, token, workdir)[0] == 200,
              "write-only manifest could not list")
    finally:
        teardown(process, ready, write_archive,
                 "run_capabilities_test write manifest")


def run_recycle_subst_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "subst-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        headers = {"Authorization": "Bearer " + token_from_url(launch_url),
                   "Content-Type": "application/json"}
        # A SUBST letter has no bin of its own: the pre-check refuses
        # instead of letting the shell permanently delete.  (The
        # all-drives grant covers the path, so this 409 comes from the
        # pre-check, not from permissions.)
        drives = ctypes.WinDLL("kernel32").GetLogicalDrives()
        letter = None
        for code in range(ord("Z"), ord("C"), -1):
            if not drives & (1 << (code - ord("A"))):
                letter = chr(code)
                break
        check(letter is not None, "no free drive letter for the SUBST check")
        aliased = subprocess.run(["subst", letter + ":", workdir],
                                 capture_output=True)
        check(aliased.returncode == 0,
              "SUBST failed: %r" %
              aliased.stderr.decode("utf-8", "replace"))
        try:
            alias = os.path.join(letter + ":\\", "subst-victim.txt")
            with open(alias, "wb") as stream:
                stream.write(b"subst")
            status, response_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/recycle",
                body=json.dumps({"paths": [alias]}).encode("utf-8"),
                headers=headers)
            check(status == 409,
                  "SUBST recycle was not refused: %s %r" % (status, body))
            check(json.loads(body.decode("utf-8"))["error"]["code"] ==
                  "no_recycle_bin",
                  "SUBST recycle reported the wrong error: %r" % body)
            check(os.path.isfile(alias),
                  "refused SUBST recycle removed the file")
        finally:
            subprocess.run(["subst", letter + ":", "/D"],
                           capture_output=True)
    finally:
        stop_process(process, "run_recycle_subst_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_delete_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "delete-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        headers = {"Authorization": "Bearer " + token,
                   "Content-Type": "application/json"}

        def delete(source, recursive=False):
            body = {"source": source}
            if recursive:
                body["recursive"] = True
            return request(port, "POST", "/__zhapp/fs/v1/delete",
                           body=json.dumps(body).encode("utf-8"),
                           headers=headers)

        check(request(port, "POST", "/__zhapp/fs/v1/delete", body=b"{}")[0] == 401,
              "delete accepted a missing token")
        check(request(port, "GET", "/__zhapp/fs/v1/delete",
                      headers=headers)[0] == 405,
              "delete accepted a non-POST method")

        victim = os.path.join(workdir, "delete-victim.txt")
        with open(victim, "wb") as stream:
            stream.write(b"delete me")
        status, response_headers, body = delete(victim)
        check(status == 200 and not os.path.exists(victim),
              "file delete failed: %s %r" % (status, body))
        victim_warnings, victim_end = _mutation_end(body, "delete")
        check(victim_end["source"] == victim and
              victim_end["entries"] == 1 and victim_end["skipped"] == 0 and
              victim_end["bytes"] == len(b"delete me") and
              not victim_warnings,
              "file delete misreported its end record: %r" % (victim_end,))

        status, response_headers, body = delete(
            os.path.join(workdir, "no-such-file"))
        check(status == 404, "delete of a missing path was not 404: %s" % status)

        empty = os.path.join(workdir, "delete-empty")
        os.mkdir(empty)
        status, response_headers, body = delete(empty)
        check(status == 200 and not os.path.exists(empty),
              "empty directory delete failed: %s %r" % (status, body))
        check(_mutation_end(body, "delete")[1]["entries"] == 1,
              "empty directory delete miscounted its root")

        full = os.path.join(workdir, "delete-full")
        os.mkdir(full)
        nested = os.path.join(full, "nested")
        os.mkdir(nested)
        child = os.path.join(nested, "child.txt")
        with open(child, "wb") as stream:
            stream.write(b"nested")
        status, response_headers, body = delete(full)
        check(status == 409,
              "non-empty delete without recursive was not refused: %s" % status)
        check(json.loads(body.decode("utf-8"))["error"]["code"] == "directory_not_empty",
              "non-empty delete reported the wrong error: %r" % body)
        check(os.path.isfile(child),
              "refused delete changed the directory tree")
        status, response_headers, body = delete(full, recursive=True)
        check(status == 200 and not os.path.exists(full),
              "recursive delete failed: %s %r" % (status, body))
        full_warnings, full_end = _mutation_end(body, "delete")
        check(full_end["entries"] == 3 and full_end["skipped"] == 0 and
              full_end["bytes"] == len(b"nested") and not full_warnings,
              "recursive delete misreported its end record: %r" % (full_end,))

        readonly = os.path.join(workdir, "delete-readonly.txt")
        with open(readonly, "wb") as stream:
            stream.write(b"readonly")
        os.chmod(readonly, 0o444)
        status, response_headers, body = delete(readonly)
        check(status == 200 and not os.path.exists(readonly),
              "readonly delete failed: %s %r" % (status, body))
        check(_mutation_end(body, "delete")[1]["entries"] == 1,
              "readonly delete miscounted its end record")

        # A reparse-point source is skipped in-stream: warned, never removed.
        junction_target = os.path.join(workdir, "delete-junction-target")
        os.mkdir(junction_target)
        junction = os.path.join(workdir, "delete-junction")
        linked = subprocess.run(
            ["cmd", "/c", "mklink", "/J", junction, junction_target],
            capture_output=True)
        check(linked.returncode == 0,
              "could not create the junction fixture: %r" %
              linked.stderr.decode("utf-8", "replace"))
        try:
            status, response_headers, body = delete(junction)
            check(status == 200,
                  "reparse-point delete status was %s: %r" % (status, body))
            link_warnings, link_end = _mutation_end(body, "delete")
            check(len(link_warnings) == 1 and
                  link_warnings[0]["code"] == "reparse_point_skipped" and
                  os.path.normcase(link_warnings[0]["path"]) ==
                  os.path.normcase(junction) and
                  link_end["entries"] == 0 and link_end["skipped"] == 1,
                  "reparse-point delete misreported its skip: %r" % (body,))
            check(os.path.isdir(junction),
                  "skipped reparse delete removed the junction")
        finally:
            os.rmdir(junction)

        # A reparse point inside the tree warns once; each ancestor left
        # non-empty then warns not_empty on its own removal failure, so
        # the stream says exactly what survived and why.
        cascade = os.path.join(workdir, "delete-cascade")
        cascade_sub = os.path.join(cascade, "sub")
        os.makedirs(cascade_sub)
        with open(os.path.join(cascade, "a.txt"), "wb") as stream:
            stream.write(b"0123456789")
        with open(os.path.join(cascade_sub, "b.txt"), "wb") as stream:
            stream.write(b"xyz")
        cascade_target = os.path.join(workdir, "delete-cascade-target")
        os.mkdir(cascade_target)
        cascade_link = os.path.join(cascade_sub, "jlink")
        linked = subprocess.run(
            ["cmd", "/c", "mklink", "/J", cascade_link, cascade_target],
            capture_output=True)
        check(linked.returncode == 0,
              "could not create the cascade fixture: %r" %
              linked.stderr.decode("utf-8", "replace"))
        status, response_headers, body = delete(cascade, recursive=True)
        check(status == 200,
              "cascade delete status was %s: %r" % (status, body))
        cascade_warnings, cascade_end = _mutation_end(body, "delete")
        check([entry["code"] for entry in cascade_warnings] ==
              ["reparse_point_skipped", "not_empty", "not_empty"],
              "cascade warnings were %r" % (cascade_warnings,))
        check(os.path.normcase(cascade_warnings[0]["path"]) ==
              os.path.normcase(cascade_link) and
              os.path.normcase(cascade_warnings[1]["path"]) ==
              os.path.normcase(cascade_sub) and
              os.path.normcase(cascade_warnings[2]["path"]) ==
              os.path.normcase(cascade),
              "cascade warnings named %r" % (cascade_warnings,))
        check(cascade_end["entries"] == 2 and cascade_end["skipped"] == 3 and
              cascade_end["bytes"] == 13,
              "cascade delete misreported its end record: %r" % (cascade_end,))
        check(os.path.isdir(cascade) and os.path.isdir(cascade_sub) and
              os.path.isdir(cascade_link) and
              not os.path.exists(os.path.join(cascade, "a.txt")) and
              not os.path.exists(os.path.join(cascade_sub, "b.txt")),
              "cascade delete removed the wrong entries")
        os.rmdir(cascade_link)
        status, response_headers, body = delete(cascade, recursive=True)
        check(status == 200 and not os.path.exists(cascade),
              "delete after removing the junction failed: %s %r" %
              (status, body))
        check(_mutation_end(body, "delete")[1]["skipped"] == 0,
              "delete after removing the junction still skipped entries")

        # Deep trees (past the retired 128-level cap) delete fully.
        deep = os.path.join(workdir, "delete-deep")
        leaf = deep
        for number in range(150):
            leaf = os.path.join(leaf, "d%03d" % number)
        os.makedirs(leaf)
        with open(os.path.join(leaf, "leaf.txt"), "wb") as stream:
            stream.write(b"leaf")
        status, response_headers, body = delete(deep, recursive=True)
        check(status == 200 and not os.path.exists(deep),
              "deep recursive delete failed: %s %r" % (status, body))
        deep_warnings, deep_end = _mutation_end(body, "delete")
        check(deep_end["entries"] == 152 and deep_end["skipped"] == 0 and
              deep_end["bytes"] == len(b"leaf") and not deep_warnings,
              "deep delete misreported its end record: %r" % (deep_end,))
    finally:
        stop_process(process, "run_delete_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_bin_test(executable, archive_path, workdir):
    ready_path = os.path.join(workdir, "bin-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        put = dict(auth)
        put["Content-Type"] = "application/json"

        def recycle_batch(paths):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/recycle",
                body=json.dumps({"paths": paths}).encode("utf-8"),
                headers=put)
            return status, json.loads(body.decode("utf-8"))

        def recycle(source):
            # A single item is a batch of one; flatten it so the round-trip
            # checks below read the same keys as before.
            status, parsed = recycle_batch([source])
            if status != 200:
                return status, parsed
            check(parsed["operation"] == "recycle" and
                  isinstance(parsed["hostMs"], int) and
                  len(parsed["results"]) == 1,
                  "batch-of-one recycle had the wrong shape: %r" % parsed)
            flat = dict(parsed["results"][0])
            flat["operation"] = parsed["operation"]
            return status, flat

        def bin_list():
            status, headers, body = request(
                port, "GET", "/__zhapp/fs/v1/bin", headers=auth)
            check(status == 200, "bin list status was %s" % status)
            records = _parse_ndjson_records(body)
            check(records and records[-1].get("type") == "end",
                  "bin list omitted its end record")
            entries = records[:-1]
            check(records[-1].get("count") == len(entries),
                  "bin list miscounted its end record")
            for entry in entries:
                check(set(entry) == {"id", "name", "path", "kind", "size",
                                     "mtime", "deleted"},
                      "bin record had the wrong keys: %r" % sorted(entry))
                check(entry["id"] and entry["name"] and
                      entry["kind"] in ("file", "directory") and
                      isinstance(entry["size"], int) and entry["size"] >= 0 and
                      isinstance(entry["mtime"], int),
                      "bin record was malformed: %r" % entry)
                check(entry["path"] is None or isinstance(entry["path"], str),
                      "bin record path was %r" % entry["path"])
                check(entry["deleted"] is None or
                      isinstance(entry["deleted"], int),
                      "bin record deleted was %r" % entry["deleted"])
            return entries

        def restore_batch(ids):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/restore",
                body=json.dumps({"paths": ids}).encode("utf-8"), headers=put)
            return status, json.loads(body.decode("utf-8"))

        def restore(item_id):
            # A single item is a batch of one.  An item failure is a 200
            # whose item carries "error", so return (http status, item).
            status, parsed = restore_batch([item_id])
            if status != 200:
                return status, parsed
            check(parsed["operation"] == "restore" and
                  isinstance(parsed["hostMs"], int) and
                  len(parsed["results"]) == 1,
                  "batch-of-one restore had the wrong shape: %r" % parsed)
            return status, parsed["results"][0]

        def error_code(item):
            return item.get("error", {}).get("code")

        def find(entries, item_id):
            for entry in entries:
                if entry["id"] == item_id:
                    return entry
            return None

        check(request(port, "GET", "/__zhapp/fs/v1/bin")[0] == 401,
              "bin list accepted a missing token")
        check(request(port, "POST", "/__zhapp/fs/v1/bin", body=b"",
                      headers=auth)[0] == 405,
              "bin list accepted a non-GET method")
        check(request(port, "POST", "/__zhapp/fs/v1/restore", body=b"{}")[0] == 401,
              "restore accepted a missing token")
        check(request(port, "GET", "/__zhapp/fs/v1/restore",
                      headers=auth)[0] == 405,
              "restore accepted a non-POST method")
        check(request(port, "POST", "/__zhapp/fs/v1/empty-bin", body=b"{}")[0] == 401,
              "empty-bin accepted a missing token")
        check(request(port, "GET", "/__zhapp/fs/v1/empty-bin",
                      headers=auth)[0] == 405,
              "empty-bin accepted a non-POST method")

        # Round-trip a file: recycle returns the bin identity, the bin
        # lists it with its original path, and restore brings it back.
        original = os.path.join(workdir, "bin-original.txt")
        with open(original, "wb") as stream:
            stream.write(b"bin round-trip")
        status, result = recycle(original)
        check(status == 200 and not os.path.exists(original),
              "bin recycle failed: %s %r" % (status, result))
        check(result["operation"] == "recycle" and
              result["source"] == original and result.get("id"),
              "bin recycle omitted the bin identity: %r" % result)
        check("$recycle.bin" in result["id"].lower(),
              "bin identity was not a bin path: %r" % result["id"])
        entry = find(bin_list(), result["id"])
        check(entry is not None, "recycled file was not listed in the bin")
        check(entry["name"] == "bin-original.txt" and
              entry["path"] == original and entry["kind"] == "file" and
              entry["size"] == len(b"bin round-trip") and
              isinstance(entry["deleted"], int),
              "bin record misdescribed the recycled file: %r" % entry)
        status, restored = restore(result["id"])
        check(status == 200 and "error" not in restored and
              restored["id"] == result["id"] and
              restored["path"] == original,
              "restore response was %s %r" % (status, restored))
        with open(original, "rb") as stream:
            check(stream.read() == b"bin round-trip",
                  "restored bytes differed")
        check(find(bin_list(), result["id"]) is None,
              "restored file was still listed in the bin")
        status, item = restore(result["id"])
        check(status == 200 and error_code(item) == "not_found",
              "second restore was not not_found: %s %r" % (status, item))

        # Round-trip a directory tree.
        tree = os.path.join(workdir, "bin-tree")
        os.mkdir(tree)
        leaf = os.path.join(tree, "leaf.txt")
        with open(leaf, "wb") as stream:
            stream.write(b"leaf")
        status, result = recycle(tree)
        check(status == 200 and not os.path.exists(tree),
              "directory recycle failed: %s %r" % (status, result))
        entry = find(bin_list(), result["id"])
        check(entry is not None and entry["kind"] == "directory" and
              entry["path"] == tree,
              "bin record misdescribed the recycled tree: %r" % entry)
        status, item = restore(result["id"])
        check(status == 200 and "error" not in item,
              "directory restore failed: %s %r" % (status, item))
        with open(leaf, "rb") as stream:
            check(stream.read() == b"leaf", "restored tree lost a file")

        # An occupied original name fails with a collision and no overwrite.
        collide = os.path.join(workdir, "collide.txt")
        with open(collide, "wb") as stream:
            stream.write(b"version one")
        status, result = recycle(collide)
        check(status == 200, "collision-fixture recycle failed: %s" % status)
        with open(collide, "wb") as stream:
            stream.write(b"version two")
        status, item = restore(result["id"])
        check(status == 200 and error_code(item) == "restore_collision",
              "occupied restore was not a collision: %s %r" % (status, item))
        with open(collide, "rb") as stream:
            check(stream.read() == b"version two",
                  "colliding restore overwrote the destination")
        check(find(bin_list(), result["id"]) is not None,
              "colliding restore dropped the bin item")
        os.unlink(collide)
        status, item = restore(result["id"])
        check(status == 200 and "error" not in item,
              "restore after clearing the collision failed: %s %r" % (status, item))
        with open(collide, "rb") as stream:
            check(stream.read() == b"version one",
                  "restored bytes differed after the collision")

        # A missing parent fails distinctly and is never recreated.
        holder = os.path.join(workdir, "bin-holder")
        inner = os.path.join(holder, "inner")
        os.makedirs(inner)
        orphan = os.path.join(inner, "orphan.txt")
        with open(orphan, "wb") as stream:
            stream.write(b"orphan")
        status, result = recycle(orphan)
        check(status == 200, "orphan-fixture recycle failed: %s" % status)
        shutil.rmtree(holder)
        status, item = restore(result["id"])
        check(status == 200 and error_code(item) == "restore_parent_missing",
              "parentless restore was not refused: %s %r" % (status, item))
        check(find(bin_list(), result["id"]) is not None,
              "parentless restore dropped the bin item")
        check(not os.path.exists(holder),
              "parentless restore recreated the parent folder")
        os.makedirs(inner)
        status, item = restore(result["id"])
        check(status == 200 and "error" not in item,
              "restore after recreating the parent failed: %s %r" % (status, item))

        # A valid path outside the bin is simply not found there.
        status, item = restore(original)
        check(status == 200 and error_code(item) == "not_found",
              "non-bin restore was not not_found: %s %r" % (status, item))

        # Batch recycle: three files in one call, results in request order,
        # each with its own bin id, plus the host's whole-call time.
        batch_dir = os.path.join(workdir, "bin-batch")
        os.mkdir(batch_dir)
        batch_files = []
        for name in ("a.txt", "b.txt", "c.txt"):
            batch_path = os.path.join(batch_dir, name)
            with open(batch_path, "wb") as stream:
                stream.write(name.encode("ascii"))
            batch_files.append(batch_path)
        status, result = recycle_batch(batch_files)
        check(status == 200 and result["operation"] == "recycle" and
              isinstance(result["hostMs"], int) and
              len(result["results"]) == 3,
              "batch recycle had the wrong shape: %s %r" % (status, result))
        batch_entries = bin_list()
        for batch_path, item in zip(batch_files, result["results"]):
            check(item["source"] == batch_path and "error" not in item and
                  "$recycle.bin" in item.get("id", "").lower(),
                  "batch recycle item was wrong: %r" % item)
            check(not os.path.exists(batch_path),
                  "batch recycle left %s in place" % batch_path)
            check(find(batch_entries, item["id"]) is not None,
                  "batch recycled item was not listed in the bin")
        # Batched restore: all three ids in one call, results in request
        # order, each original back in place, plus the host's whole-call time.
        batch_ids = [item["id"] for item in result["results"]]
        status, restored = restore_batch(batch_ids)
        check(status == 200 and restored["operation"] == "restore" and
              isinstance(restored["hostMs"], int) and
              len(restored["results"]) == 3,
              "batch restore had the wrong shape: %s %r" % (status, restored))
        for batch_path, batch_id, item in zip(batch_files, batch_ids,
                                              restored["results"]):
            check(item["id"] == batch_id and "error" not in item and
                  item["path"] == batch_path and os.path.isfile(batch_path),
                  "batch restore item was wrong: %r" % item)
        batch_entries = bin_list()
        for batch_id in batch_ids:
            check(find(batch_entries, batch_id) is None,
                  "batch restored item was still listed in the bin")

        # Per-item outcomes inside one batch: a live id, an id that is already
        # gone and an id for a name that is occupied each report on their own,
        # and the live one is still restored.
        status, result = recycle_batch([batch_files[0], batch_files[1]])
        check(status == 200 and len(result["results"]) == 2,
              "mixed-batch fixture recycle failed: %s %r" % (status, result))
        live_id = result["results"][0]["id"]
        occupied_id = result["results"][1]["id"]
        with open(batch_files[1], "wb") as stream:
            stream.write(b"occupant")
        status, restored = restore_batch(
            [occupied_id, live_id, batch_ids[2]])
        check(status == 200 and len(restored["results"]) == 3,
              "mixed restore had the wrong shape: %s %r" % (status, restored))
        mixed = restored["results"]
        check(error_code(mixed[0]) == "restore_collision" and
              mixed[0]["id"] == occupied_id,
              "occupied item was not a collision: %r" % mixed[0])
        check("error" not in mixed[1] and mixed[1]["path"] == batch_files[0] and
              os.path.isfile(batch_files[0]),
              "live item was not restored next to a failing one: %r" % mixed[1])
        check(error_code(mixed[2]) == "not_found",
              "already-restored item was not not_found: %r" % mixed[2])
        with open(batch_files[1], "rb") as stream:
            check(stream.read() == b"occupant",
                  "colliding batch item overwrote the destination")
        os.unlink(batch_files[1])
        status, item = restore(occupied_id)
        check(status == 200 and "error" not in item and
              os.path.isfile(batch_files[1]),
              "restore after clearing the batch collision failed: %s %r" %
              (status, item))

        # Restore validation is all-or-nothing, like recycle: a bad request
        # shape, a duplicate id, the old single-id body, an empty list and
        # more than 256 ids are all refused before the shell runs.
        status, result = recycle_batch([batch_files[0]])
        check(status == 200 and "error" not in result["results"][0],
              "validation fixture recycle failed: %s %r" % (status, result))
        fixture_id = result["results"][0]["id"]
        status, result = restore_batch([fixture_id, fixture_id])
        check(status == 400 and
              result["error"]["code"] == "invalid_request" and
              "paths[1]: " in result["error"]["message"],
              "duplicate restore id was not rejected: %s %r" % (status, result))
        status, result = restore_batch([fixture_id, "relative-id"])
        check(status == 400 and
              result["error"]["code"] == "invalid_request" and
              "paths[1]: " in result["error"]["message"],
              "relative restore id was not rejected: %s %r" % (status, result))
        status, result = restore_batch(["C:\\x"] * 257)
        check(status == 413 and result["error"]["code"] == "restore_limit",
              "over-cap restore was not 413 restore_limit: %s %r" %
              (status, result))
        for old_body in ({"id": fixture_id}, {"path": fixture_id},
                         {"paths": []}, {}):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/restore",
                body=json.dumps(old_body).encode("utf-8"), headers=put)
            check(status == 400 and
                  json.loads(body.decode("utf-8"))["error"]["code"] ==
                  "invalid_request",
                  "old restore body %r was not rejected: %s %r" %
                  (old_body, status, body))
        check(find(bin_list(), fixture_id) is not None,
              "a rejected restore request dropped the bin item")
        check(request(port, "POST", "/__zhapp/fs/v1/restore", body=b"{}")[0] == 401,
              "restore accepted a missing token")
        status, item = restore(fixture_id)
        check(status == 200 and "error" not in item,
              "cleanup restore of the validation fixture failed: %s %r" %
              (status, item))

        # Validation is all-or-nothing: a bad item 2 fails the request,
        # names its index, and nothing at all is recycled.
        status, result = recycle_batch(
            [batch_files[0], os.path.join(batch_dir, "no-such.txt"),
             batch_files[1]])
        check(status == 404 and
              result["error"]["message"].startswith("paths[1]: "),
              "failing item 2 was not reported by index: %s %r" %
              (status, result))
        check(os.path.isfile(batch_files[0]) and os.path.isfile(batch_files[1]),
              "a failed batch validation still recycled items")

        # Duplicates (case-insensitively) and nested pairs are refused
        # before any shell work.
        for bad_paths, label in (
                ([batch_files[0], batch_files[0]], "duplicate"),
                ([batch_files[0], batch_files[0].upper()], "case-variant duplicate"),
                ([batch_dir, batch_files[0]], "parent then child"),
                ([batch_files[0], batch_dir], "child then parent")):
            status, result = recycle_batch(bad_paths)
            check(status == 400 and
                  result["error"]["code"] == "invalid_request" and
                  "paths[1]: " in result["error"]["message"],
                  "%s batch was not rejected: %s %r" % (label, status, result))
            check(os.path.isfile(batch_files[0]),
                  "a rejected %s batch recycled an item" % label)

        # Over the 256-path cap is a 413 before any path is examined.
        status, result = recycle_batch(["C:\\x"] * 257)
        check(status == 413 and result["error"]["code"] == "recycle_limit",
              "over-cap batch was not 413 recycle_limit: %s %r" %
              (status, result))

        # There is no single-item form: the old bodies and an empty list
        # are 400 invalid_request.
        for old_body in ({"source": batch_files[0]}, {"path": batch_files[0]},
                         {"paths": []}, {}):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/recycle",
                body=json.dumps(old_body).encode("utf-8"), headers=put)
            check(status == 400 and
                  json.loads(body.decode("utf-8"))["error"]["code"] ==
                  "invalid_request",
                  "old recycle body %r was not rejected: %s %r" %
                  (old_body, status, body))
            check(os.path.isfile(batch_files[0]),
                  "a rejected old-form body recycled the file")

        # The investigation route is gone, and the batch route keeps its
        # token check.
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/recycle-fast",
            body=json.dumps({"source": batch_files[0]}).encode("utf-8"),
            headers=put)
        check(status == 404, "/recycle-fast still exists: %s %r" % (status, body))
        check(os.path.isfile(batch_files[0]),
              "/recycle-fast removed the file")
        check(request(port, "POST", "/__zhapp/fs/v1/recycle", body=b"{}")[0] == 401,
              "recycle accepted a missing token")

        # Empty-bin executes against global shared state, so the automated
        # suite only proves its validation surface, never a real emptying.
        check(request(port, "POST", "/__zhapp/fs/v1/empty-bin",
                      body=b"not json", headers=put)[0] == 400,
              "empty-bin accepted a malformed body")
    finally:
        stop_process(process, "run_bin_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)


def run_exec_test(executable, archive_path, workdir):
    # Launched programs are always the test stub built into zhapp itself
    # (--test-stub writes a marker file and exits); the suite never
    # launches a real application, and reveal is validation-only because
    # executing it would open a real Explorer window.
    stub = os.path.abspath(executable)
    ready_path = os.path.join(workdir, "exec-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        put = dict(auth)
        put["Content-Type"] = "application/json"

        def wait_for_marker(path, timeout=5.0):
            deadline = time.time() + timeout
            while time.time() < deadline:
                if os.path.exists(path):
                    return True
                time.sleep(0.05)
            return False

        check(request(port, "POST", "/__zhapp/fs/v1/process",
                      body=b"{}")[0] == 401,
              "process accepted a missing token")
        check(request(port, "GET", "/__zhapp/fs/v1/process",
                      headers=auth)[0] == 405,
              "process accepted a non-POST method")
        check(request(port, "POST", "/__zhapp/fs/v1/shell-exec",
                      body=b"{}")[0] == 401,
              "shell-exec accepted a missing token")
        check(request(port, "POST", "/__zhapp/fs/v1/shell-open",
                      body=b"{}")[0] == 401,
              "shell-open accepted a missing token")
        check(request(port, "POST", "/__zhapp/fs/v1/verbs",
                      body=b"{}")[0] == 401,
              "verbs accepted a missing token")
        check(request(port, "POST", "/__zhapp/fs/v1/reveal",
                      body=b"{}")[0] == 401,
              "reveal accepted a missing token")

        # CreateProcess with a command line, waited exit code, marker file.
        marker = os.path.join(workdir, "stub marker.txt")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/process",
            body=json.dumps({
                "commandLine": '"%s" --test-stub "%s" 7' % (stub, marker),
                "wait": True}).encode("utf-8"),
            headers=put)
        check(status == 200, "process launch failed: %s %r" % (status, body))
        result = json.loads(body.decode("utf-8"))
        check(result["operation"] == "process" and result["pid"] > 0 and
              result["exitCode"] == 7,
              "process response was %r" % result)
        check(os.path.isfile(marker), "stub marker was not written")
        with open(marker, "rb") as stream:
            check(stream.read() == b"ok", "stub marker had the wrong bytes")

        # Environment and working directory pass through to the child.
        envdir = os.path.join(workdir, "stub-env")
        os.mkdir(envdir)
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/process",
            body=json.dumps({
                "commandLine": '"%s" --test-stub rel-marker.txt 0' % stub,
                "directory": envdir,
                "environment": {"ZHAPP_STUB_VALUE": "env-ok-123"},
                "wait": True}).encode("utf-8"),
            headers=put)
        check(status == 200, "process env/cwd launch failed: %s %r" %
              (status, body))
        landed = os.path.join(envdir, "rel-marker.txt")
        with open(landed, "rb") as stream:
            check(stream.read() == b"env-ok-123",
                  "child did not inherit the environment")

        # Unwaited launch returns the pid without an exit code.
        nowait = os.path.join(workdir, "stub-nowait.txt")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/process",
            body=json.dumps({
                "commandLine": '"%s" --test-stub "%s" 0' % (stub, nowait)}).encode("utf-8"),
            headers=put)
        check(status == 200, "unwaited process failed: %s %r" % (status, body))
        result = json.loads(body.decode("utf-8"))
        check(result["pid"] > 0 and "exitCode" not in result,
              "unwaited process response was %r" % result)
        check(wait_for_marker(nowait), "unwaited stub never wrote its marker")

        # Process validation.
        for bad in ({}, {"commandLine": ""}, {"commandLine": "x" * 32768},
                    {"commandLine": "x", "directory": "relative"},
                    {"commandLine": "x", "environment": {"a": 1}},
                    {"commandLine": "x", "environment": ["a"]},
                    {"commandLine": "x", "wait": "yes"}):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/process",
                body=json.dumps(bad).encode("utf-8"), headers=put)
            check(status == 400,
                  "process accepted %r: %s" % (bad, status))

        # ShellExecuteEx with parameters writes the marker through the shell.
        smarker = os.path.join(workdir, "shell marker.txt")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/shell-exec",
            body=json.dumps({
                "path": stub,
                "parameters": '--test-stub "%s" 5' % smarker}).encode("utf-8"),
            headers=put)
        check(status == 200, "shell-exec failed: %s %r" % (status, body))
        result = json.loads(body.decode("utf-8"))
        check(result["operation"] == "shell-exec" and result["pid"] > 0,
              "shell-exec response was %r" % result)
        check(wait_for_marker(smarker),
              "shell-executed stub never wrote its marker")

        # Shell failures pass through unclassified: one status plus the
        # raw shell value.  Anything more exotic is marked for future
        # verification if ever encountered (see send_shell_error).

        # Shell-exec validation.
        for bad in ({}, {"path": "relative"},
                    {"path": stub, "verb": "bad verb"},
                    {"path": stub, "show": "sideways"},
                    {"path": stub, "directory": "relative"}):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/shell-exec",
                body=json.dumps(bad).encode("utf-8"), headers=put)
            check(status == 400,
                  "shell-exec accepted %r: %s" % (bad, status))

        # Shell-open shares its implementation with the proven shell-exec
        # path and takes no parameters, so there is nothing headless it
        # could execute here: the stub needs its flag, and anything else
        # opens real UI.  Covered below are validation and lookup only.

        # Shell-open validation and missing-target lookup.
        for bad in ({}, {"path": "relative"}, {"path": stub, "verb": "a/b"}):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/shell-open",
                body=json.dumps(bad).encode("utf-8"), headers=put)
            check(status == 400,
                  "shell-open accepted %r: %s" % (bad, status))
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/shell-open",
            body=json.dumps({"path": os.path.join(workdir, "no-such-target")}).encode("utf-8"),
            headers=put)
        check(status == 500,
              "shell-open of a missing path did not fail through: %s" % status)
        error = json.loads(body.decode("utf-8"))["error"]
        check(error["code"] == "shell_error" and error["shellCode"] == 2,
              "shell failure did not bubble its value: %r" % body)

        # Verb listing for a plain text file.
        probe = os.path.join(workdir, "verbs-probe.txt")
        with open(probe, "wb") as stream:
            stream.write(b"probe")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/verbs",
            body=json.dumps({"path": probe}).encode("utf-8"),
            headers=put)
        check(status == 200, "verbs failed: %s %r" % (status, body))
        verbs = json.loads(body.decode("utf-8"))
        check(isinstance(verbs, list) and verbs,
              "verbs did not return a non-empty array")
        for entry in verbs:
            check(set(entry) == {"verb", "label"} and
                  isinstance(entry["verb"], str) and
                  isinstance(entry["label"], str),
                  "verb entry was malformed: %r" % entry)
        check(any(entry["verb"].lower() == "open" for entry in verbs),
              "verbs omitted open: %r" % verbs)
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/verbs",
            body=json.dumps({"path": os.path.join(workdir, "no-such-file")}).encode("utf-8"),
            headers=put)
        check(status == 404, "verbs of a missing path was not 404: %s" % status)

        # Reveal is validation-only: a missing target refuses before any
        # Explorer window could open, and quoted paths are rejected.
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/reveal",
            body=json.dumps({"path": os.path.join(workdir, "no-such-file")}).encode("utf-8"),
            headers=put)
        check(status == 404, "reveal of a missing path was not 404: %s" % status)
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/reveal",
            body=json.dumps({"path": "C:\\x\" /evil"}).encode("utf-8"),
            headers=put)
        check(status == 400, "reveal accepted a quoted path: %s" % status)
    finally:
        stop_process(process, "run_exec_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)

    # Exec routes need the exec capability: read alone refuses, exec allows.
    read_archive = os.path.join(workdir, "exec-read-%d.zhapp" % os.getpid())
    make_archive(read_archive,
                 "<!doctype html><title>exec read %d</title>" % os.getpid())
    read_ready = read_archive + ".ready"
    environment = os.environ.copy()
    environment.pop("ZHAPP_TEST_AUTO_GRANT", None)
    environment.pop("ZHAPP_TEST_AUTO_DENY", None)
    read_process = subprocess.Popen(
        [executable, read_archive, "--no-browser", "--port", "0",
         "--ready-file", read_ready, "--idle-timeout", "120",
         "--allow", "r--"],
        cwd=workdir, env=environment,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        url = wait_for_ready(read_ready, read_process)
        port = split_url(url)
        token = token_from_url(url)
        put = {"Authorization": "Bearer " + token,
               "Content-Type": "application/json"}
        probe = os.path.join(workdir, "verbs-probe.txt")
        cases = (("/__zhapp/fs/v1/verbs", {"path": probe}),
                 ("/__zhapp/fs/v1/shell-open", {"path": stub}),
                 ("/__zhapp/fs/v1/reveal", {"path": probe}),
                 ("/__zhapp/fs/v1/shell-exec", {"path": stub}),
                 ("/__zhapp/fs/v1/process", {"commandLine": "x"}))
        for target, payload in cases:
            status, headers, body = request(
                port, "POST", target,
                body=json.dumps(payload).encode("utf-8"), headers=put)
            check(status == 403,
                  "%s was not refused without exec: %s" % (target, status))
            check(json.loads(body.decode("utf-8"))["error"].get("capability") == "exec",
                  "%s did not name the exec capability: %r" % (target, body))
    finally:
        stop_process(read_process, "run_exec_test read-only")
        for path in (read_ready, read_archive):
            if os.path.exists(path):
                os.unlink(path)

    exec_archive = os.path.join(workdir, "exec-exec-%d.zhapp" % os.getpid())
    make_archive(exec_archive,
                 "<!doctype html><title>exec exec %d</title>" % os.getpid())
    exec_ready = exec_archive + ".ready"
    exec_process = subprocess.Popen(
        [executable, exec_archive, "--no-browser", "--port", "0",
         "--ready-file", exec_ready, "--idle-timeout", "120",
         "--allow", "r-x"],
        cwd=workdir, env=environment,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        url = wait_for_ready(exec_ready, exec_process)
        port = split_url(url)
        token = token_from_url(url)
        put = {"Authorization": "Bearer " + token,
               "Content-Type": "application/json"}
        probe = os.path.join(workdir, "verbs-probe.txt")
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/verbs",
            body=json.dumps({"path": probe}).encode("utf-8"), headers=put)
        check(status == 200, "--allow r-x could not list verbs: %s" % status)
    finally:
        stop_process(exec_process, "run_exec_test exec")
        for path in (exec_ready, exec_archive):
            if os.path.exists(path):
                os.unlink(path)


def run_storage_test(executable, content_path, storage_path, workdir):
    """The permission-free /__zhapp/storage file beside the content."""
    ready_path = os.path.join(workdir, "storage-ready-%d.txt" % os.getpid())
    elsewhere = os.path.join(workdir, "storage-elsewhere-%d.bin" % os.getpid())
    command = [executable, content_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", "120"]
    # ZHAPP_TEST_AUTO_GRANT is deliberately not set: a permission prompt
    # would hang this test, which proves the route is permission-free.
    if os.path.exists(storage_path):
        os.unlink(storage_path)
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        route = "/__zhapp/storage"

        check(request(port, "GET", route)[0] == 401,
              "storage GET without a token was not rejected")
        check(request(port, "PUT", route, body=b"x")[0] == 401,
              "storage PUT without a token was not rejected")
        check(request(port, "GET", route, headers=auth)[0] == 404,
              "missing storage file was not reported as 404")

        payload = b'{"theme":"dark","count":1}\n'
        status, headers, body = request(port, "PUT", route, body=payload,
                                        headers=auth)
        check(status == 200, "storage PUT status was %s" % status)
        with open(storage_path, "rb") as stream:
            check(stream.read() == payload,
                  "storage file was not written beside the content")
        status, headers, body = request(port, "GET", route, headers=auth)
        check(status == 200 and body == payload,
              "storage GET did not return the stored bytes")

        check(request(port, "PUT", route, body=b"short", headers=auth)[0] == 200,
              "storage replace failed")
        status, headers, body = request(port, "GET", route, headers=auth)
        check(status == 200 and body == b"short",
              "storage PUT did not replace the whole file")

        # The client must not be able to choose the destination or mode.
        redirect = dict(auth)
        redirect["X-Zhapp-Path"] = base64.urlsafe_b64encode(
            elsewhere.encode("utf-8")).rstrip(b"=").decode("ascii")
        redirect["X-Zhapp-Write-Mode"] = "append"
        check(request(port, "PUT", route, body=b"abc", headers=redirect)[0] == 200,
              "storage PUT with extra headers failed")
        check(not os.path.exists(elsewhere),
              "storage PUT honored a client-supplied path")
        status, headers, body = request(port, "GET", route, headers=auth)
        check(body == b"abc", "storage PUT honored a client-supplied write mode")

        # Send only headers so the server's early 413 cannot reset the socket
        # while the client is still sending a body.
        connection = socket.create_connection(("127.0.0.1", port), timeout=5)
        try:
            connection.sendall(
                ("PUT %s HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                 "Authorization: Bearer %s\r\n"
                 "Content-Length: %d\r\n\r\n" %
                 (route, token, 1024 * 1024 + 1)).encode("ascii"))
            reply = connection.recv(4096)
        finally:
            connection.close()
        check(reply.split(b" ", 2)[1] == b"413",
              "oversize storage PUT was not rejected with 413")
        check(request(port, "GET", route, headers=auth)[2] == b"abc",
              "oversize storage PUT changed the stored file")

        limit = b"z" * (1024 * 1024)
        check(request(port, "PUT", route, body=limit, headers=auth)[0] == 200,
              "storage PUT of exactly 1 MB was rejected")
        status, headers, body = request(port, "GET", route, headers=auth)
        check(status == 200 and body == limit,
              "1 MB storage file did not round-trip")

        check(request(port, "POST", route, body=b"x", headers=auth)[0] == 405,
              "storage accepted an unsupported method")
    finally:
        stop_process(process, "run_storage_test")
        for path in (ready_path, storage_path, elsewhere):
            if os.path.exists(path):
                os.unlink(path)


def run_clipboard_test(executable, content_path, workdir):
    """Bearer-authenticated OS clipboard text in both directions, no prompt."""
    try:
        user32 = ctypes.windll.user32
    except AttributeError:
        print("SKIP clipboard: clipboard tests need the Windows user32 API")
        return
    ready_path = os.path.join(workdir, "clipboard-ready-%d.txt" % os.getpid())
    command = [executable, content_path, "--no-browser", "--port", "0",
               "--ready-file", ready_path, "--idle-timeout", "120"]
    # ZHAPP_TEST_AUTO_GRANT is deliberately not set: this route is
    # bearer-only and must not prompt.
    try:
        user32.OpenClipboard(None)
        user32.EmptyClipboard()
        user32.CloseClipboard()
    except Exception:
        try:
            user32.CloseClipboard()
        except Exception:
            pass
        print("SKIP clipboard: the OS clipboard is busy")
        return
    process = subprocess.Popen(
        command, cwd=workdir,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}
        route = "/__zhapp/clipboard/v1/text"

        check(request(port, "GET", route)[0] == 401,
              "clipboard GET without a token was not rejected")
        check(request(port, "PUT", route, body=b"x")[0] == 401,
              "clipboard PUT without a token was not rejected")
        check(request(port, "POST", route, body=b"x", headers=auth)[0] == 405,
              "clipboard accepted an unsupported method")

        payload = "zhapp clipboard round-trip caf\u00e9 \U0001f600".encode("utf-8")
        put_headers = dict(auth)
        put_headers["Content-Type"] = "text/plain; charset=utf-8"
        status, headers, body = request(port, "PUT", route, body=payload,
                                        headers=put_headers)
        check(status == 200, "clipboard PUT status was %s" % status)
        check(json.loads(body.decode("utf-8")).get("bytesWritten") == len(payload),
              "clipboard PUT omitted the UTF-8 byte count")

        # A >32K payload must survive the chunked heap converter, not the
        # 32767-capped path converter.
        # Build on a character boundary so the value stays valid UTF-8.
        large = ("caf\u00e9 \U0001f600 " * 3636).encode("utf-8")
        status, headers, body = request(port, "PUT", route, body=large,
                                        headers=put_headers)
        check(status == 200, "large clipboard PUT status was %s" % status)
        check(json.loads(body.decode("utf-8")).get("bytesWritten") == len(large),
              "large clipboard PUT omitted the UTF-8 byte count")
        status, headers, body = request(port, "GET", route, headers=auth)
        check(status == 200 and body == large,
              "large clipboard GET did not return the stored text")
        check(headers.get("content-type", "").startswith("text/plain"),
              "clipboard GET did not use text/plain")

        status, headers, body = request(port, "GET", "/__zhapp/no-such-route",
                                        headers=auth)
        check(status == 404, "unknown clipboard route status was %s" % status)

        try:
            user32.OpenClipboard(None)
            user32.EmptyClipboard()
            user32.CloseClipboard()
        except Exception:
            pass
        status, headers, body = request(port, "GET", route, headers=auth)
        check(status == 404,
              "empty clipboard read status was %s" % status)
        check(json.loads(body.decode("utf-8"))["error"]["code"] == "clipboard_empty",
              "empty clipboard read omitted the clipboard_empty code")

        bad_headers = dict(put_headers)
        status, headers, body = request(port, "PUT", route,
                                        body=b"\xff\xfe invalid",
                                        headers=bad_headers)
        check(status == 400, "invalid UTF-8 clipboard PUT status was %s" % status)
    finally:
        stop_process(process, "run_clipboard_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)
        try:
            user32.OpenClipboard(None)
            user32.EmptyClipboard()
            user32.CloseClipboard()
        except Exception:
            pass


def run_permission_manifest_test(executable, workdir):
    archive_path = os.path.join(workdir, "permission-manifest-%d.zhapp" % os.getpid())
    first_ready = os.path.join(workdir, "permission-manifest-first-%d.txt" % os.getpid())
    second_ready = os.path.join(workdir, "permission-manifest-second-%d.txt" % os.getpid())
    make_permission_archive(archive_path, "unique-%d" % os.getpid())
    first = None
    second = None
    try:
        first = subprocess.Popen(
            [executable, archive_path, "--no-browser", "--port", "0",
             "--ready-file", first_ready, "--idle-timeout", "120"],
            cwd=workdir,
            env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        first_url = wait_for_ready(first_ready, first)
        stop_process(first)
        first = None

        second = subprocess.Popen(
            [executable, archive_path, "--no-browser", "--port", "0",
             "--ready-file", second_ready, "--idle-timeout", "120"],
            cwd=workdir,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        second_url = wait_for_ready(second_ready, second)
        target = os.path.join(workdir, "manifest-startup-grant.txt")
        encoded_path = base64.urlsafe_b64encode(
            target.encode("utf-8")).rstrip(b"=").decode("ascii")
        headers = {
            "Authorization": "Bearer " + token_from_url(second_url),
            "Content-Type": "application/octet-stream",
            "X-Zhapp-Path": encoded_path,
            "X-Zhapp-Write-Mode": "replace",
        }
        status, headers, body = request(
            split_url(second_url), "PUT", "/__zhapp/fs/v1/write",
            body=b"startup manifest grant\n", headers=headers)
        check(status == 200,
              "startup permission manifest did not persist its folder grant")
    finally:
        stop_process(first)
        stop_process(second)
        for path in (first_ready, second_ready, archive_path):
            if os.path.exists(path):
                os.unlink(path)


def run_permission_manifest_denial_test(executable, workdir):
    archive_path = os.path.join(workdir, "permission-denial-%d.zhapp" % os.getpid())
    ready_path = os.path.join(workdir, "permission-denial-ready-%d.txt" % os.getpid())
    make_permission_archive(archive_path, "deny-%d" % os.getpid())
    process = None
    try:
        process = subprocess.Popen(
            [executable, archive_path, "--no-browser", "--port", "0",
             "--ready-file", ready_path, "--idle-timeout", "120"],
            cwd=workdir,
            env=dict(os.environ, ZHAPP_TEST_AUTO_DENY="1"),
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        url = wait_for_ready(ready_path, process)
        status, unused_headers, body = request(split_url(url), "GET", "/")
        check(status == 200 and b"permission manifest" in body,
              "denying startup permission prevented the application from loading")
    finally:
        stop_process(process)
        for path in (ready_path, archive_path):
            if os.path.exists(path):
                os.unlink(path)


def run_bare_permission_manifest_test(executable, workdir):
    html_path = os.path.join(workdir, "permission-manifest-%d.html" % os.getpid())
    manifest_path = os.path.splitext(html_path)[0] + ".permissions"
    first_ready = os.path.join(workdir, "bare-permission-first-%d.txt" % os.getpid())
    second_ready = os.path.join(workdir, "bare-permission-second-%d.txt" % os.getpid())
    with open(html_path, "w", encoding="utf-8") as stream:
        stream.write("<!doctype html><title>bare permission manifest</title>")
    with open(manifest_path, "w", encoding="ascii", newline="") as stream:
        stream.write("# unique-%d\nread=true\nwrite=true\n"
                     "scope=content_folder\n" % os.getpid())
    first = None
    second = None
    try:
        for process_name, ready_path, environment in (
                ("first", first_ready, dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1")),
                ("second", second_ready, os.environ.copy())):
            process = subprocess.Popen(
                [executable, html_path, "--no-browser", "--port", "0",
                 "--ready-file", ready_path, "--idle-timeout", "120"],
                cwd=workdir, env=environment,
                creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            if process_name == "first":
                first = process
            else:
                second = process
            url = wait_for_ready(ready_path, process)
            if process_name == "first":
                stop_process(first)
                first = None
            else:
                target = os.path.join(workdir, "bare-manifest-grant.txt")
                headers = {
                    "Authorization": "Bearer " + token_from_url(url),
                    "Content-Type": "application/octet-stream",
                    "X-Zhapp-Path": base64.urlsafe_b64encode(
                        target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                    "X-Zhapp-Write-Mode": "replace",
                }
                status, unused_headers, unused_body = request(
                    split_url(url), "PUT", "/__zhapp/fs/v1/write",
                    body=b"bare startup manifest grant\n", headers=headers)
                check(status == 200,
                      "bare HTML permission manifest did not persist its grant")
    finally:
        stop_process(first)
        stop_process(second)
        for path in (first_ready, second_ready, html_path, manifest_path):
            if os.path.exists(path):
                os.unlink(path)


def run_allow_flag_test(executable, workdir, file_manager):
    archive_path = os.path.join(workdir, "allow-flag-%d.zhapp" % os.getpid())
    make_archive(archive_path,
                 "<!doctype html><title>allow flag %d</title>" % os.getpid())
    tag = [0]

    def launch(extra, environment):
        tag[0] += 1
        ready = os.path.join(workdir, "allow-flag-%d-%d.txt" %
                             (os.getpid(), tag[0]))
        process = subprocess.Popen(
            [executable, archive_path, "--no-browser", "--port", "0",
             "--ready-file", ready, "--idle-timeout", "120"] + extra,
            cwd=workdir, env=environment,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        url = wait_for_ready(ready, process)
        return process, ready, split_url(url), token_from_url(url)

    def teardown(process, ready, context):
        stop_process(process, context)
        if os.path.exists(ready):
            os.unlink(ready)

    def clean_env():
        environment = os.environ.copy()
        environment.pop("ZHAPP_TEST_AUTO_GRANT", None)
        environment.pop("ZHAPP_TEST_AUTO_DENY", None)
        return environment

    def write_target(port, token, target):
        headers = {
            "Authorization": "Bearer " + token,
            "Content-Type": "application/octet-stream",
            "X-Zhapp-Path": base64.urlsafe_b64encode(
                target.encode("utf-8")).rstrip(b"=").decode("ascii"),
            "X-Zhapp-Write-Mode": "replace",
        }
        return request(port, "PUT", "/__zhapp/fs/v1/write",
                       body=b"allow flag bytes\n", headers=headers)

    target = os.path.join(workdir, "allow-flag-grant.txt")
    first = second = third = fourth = None
    try:
        # --allow rw- grants writes without prompting; the grant persists.
        first, first_ready, port, token = launch(["--allow", "rw-"],
                                                 clean_env())
        status, headers, body = write_target(port, token, target)
        check(status == 200,
              "--allow rw- did not grant the write: %s %r" % (status, body))
        teardown(first, first_ready, "run_allow_flag_test grant")
        first = None

        # Same identity under deny-everything-else: the persisted grant
        # still applies when nothing restricts it.
        denied = clean_env()
        denied["ZHAPP_TEST_AUTO_DENY"] = "1"
        second, second_ready, port, token = launch([], denied)
        status, headers, body = write_target(port, token, target)
        check(status == 200,
              "--allow rw- grant did not persist across restarts: %s %r" %
              (status, body))
        teardown(second, second_ready, "run_allow_flag_test persist")
        second = None

        # --allow r-- filters the persisted write grant: reads work,
        # writes refuse with the capability named, nothing prompts.
        third, third_ready, port, token = launch(["--allow", "r--"],
                                                 clean_env())
        status, headers, body = write_target(port, token, target)
        check(status == 403,
              "--allow r-- did not refuse the persisted write grant: %s %r" %
              (status, body))
        error = json.loads(body.decode("utf-8"))["error"]
        check(error["code"] == "permission_required",
              "--allow r-- refusal had the wrong code: %r" % body)
        if file_manager:
            check(error.get("capability") == "write",
                  "--allow r-- refusal did not name write: %r" % body)
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/read",
            body=json.dumps({"path": target, "offset": 0,
                             "length": 0}).encode("utf-8"),
            headers={"Authorization": "Bearer " + token,
                     "Content-Type": "application/json"})
        check(status == 200,
              "--allow r-- could not read: %s %r" % (status, body))
        teardown(third, third_ready, "run_allow_flag_test restrict")
        third = None

        # Control: without a spec the persisted write grant works again,
        # proving the 403 came from the mask and nothing else.
        fourth, fourth_ready, port, token = launch([], denied)
        status, headers, body = write_target(port, token, target)
        check(status == 200,
              "persisted write grant did not survive the masked run: %s %r" %
              (status, body))
    finally:
        stop_process(first, "run_allow_flag_test")
        stop_process(second, "run_allow_flag_test")
        stop_process(third, "run_allow_flag_test")
        stop_process(fourth, "run_allow_flag_test")
        if os.path.exists(archive_path):
            os.unlink(archive_path)


def run_resume_test(executable, archive_path, workdir):
    first_ready = os.path.join(workdir, "resume-first-%d.txt" % os.getpid())
    second_ready = os.path.join(workdir, "resume-second-%d.txt" % os.getpid())
    first = subprocess.Popen(
        [executable, archive_path, "--no-browser", "--port", "0",
         "--ready-file", first_ready, "--idle-timeout", "120"],
        cwd=workdir, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    second = None
    try:
        first_url = wait_for_ready(first_ready, first)
        first_port = split_url(first_url)
        token = token_from_url(first_url)
        stop_process(first)
        second = subprocess.Popen(
            [executable, archive_path, "--no-browser", "--port", str(first_port),
             "--ready-file", second_ready, "--idle-timeout", "120",
             "--resume-token", token],
            cwd=workdir,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        resumed_url = wait_for_ready(second_ready, second)
        check(split_url(resumed_url) == first_port,
              "restart command did not preserve the bound port")
        check(token_from_url(resumed_url) == token,
              "--resume-token did not preserve the bearer token")
    finally:
        stop_process(first)
        stop_process(second)
        for path in (first_ready, second_ready):
            if os.path.exists(path):
                os.unlink(path)


def run_file_browser_demo(executable, workdir):
    """Serve the real standalone demo and exercise its gateway wire contract."""
    demo_path = os.path.join(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))), "examples", "file-browser.html")
    with open(demo_path, "rb") as stream:
        expected_html = stream.read()

    fixture_root = os.path.join(workdir, "browser fixtures #100% &")
    os.mkdir(fixture_root)
    nested = os.path.join(fixture_root, "nested")
    empty = os.path.join(fixture_root, "empty")
    unicode_dir = os.path.join(fixture_root, "\u65e5\u672c\u8a9e caf\u00e9 #100% &")
    for directory in (nested, empty, unicode_dir):
        os.mkdir(directory)
    os.mkdir(os.path.join(nested, "grandchild"))
    preview_limit = 2 * 1024 * 1024
    # The gateway still supports optional range reads, independently of the
    # demo's whole-file requests. Keep those API regressions below too.
    diagnostic_size = 10 * 1024 * 1024
    diagnostic_tail = b"\nDIAGNOSTIC-END\n"
    diagnostic_payload = b"a" * (diagnostic_size - len(diagnostic_tail)) + diagnostic_tail
    payloads = {
        os.path.join(fixture_root, "hostile # & %.html"):
            b'<!doctype html><script>parent.document.body.textContent="owned"</script>'
            b'<img src="https://invalid.example/tracker" onerror="alert(1)">',
        os.path.join(fixture_root, "binary # & %.bin"): bytes(range(256)) * 4,
        os.path.join(fixture_root, "large.bin"): b"0123456789abcdef" *
            ((preview_limit // 16) + 7),
        os.path.join(fixture_root, "diagnostic-10MiB.txt"): diagnostic_payload,
        os.path.join(nested, "child.txt"): b"nested child\n",
        os.path.join(unicode_dir, "\u96ea caf\u00e9 #100% &.txt"):
            "Unicode \u96ea caf\u00e9\n".encode("utf-8"),
        os.path.join(unicode_dir, "zero bytes.txt"): b"",
    }
    for path, payload in payloads.items():
        with open(path, "wb") as stream:
            stream.write(payload)

    ready_path = os.path.join(workdir, "browser-ready-%d.txt" % os.getpid())
    command = [executable, demo_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        auth = {"Authorization": "Bearer " + token_from_url(launch_url),
                "Content-Type": "application/json"}

        status, headers, body = request(port, "GET", "/")
        check(status == 200 and body == expected_html,
              "real file-browser demo was not served byte-for-byte at root")
        check(headers.get("content-type", "").startswith("text/html"),
              "real demo MIME type was wrong")
        check(int(headers.get("content-length", "-1")) == len(expected_html),
              "real demo GET Content-Length was wrong")
        status, headers, body = request(port, "HEAD", "/")
        check(status == 200 and body == b"",
              "real demo HEAD status/body was wrong")
        check(int(headers.get("content-length", "-1")) == len(expected_html),
              "real demo HEAD Content-Length was wrong")
        check(headers.get("content-type", "").startswith("text/html"),
              "real demo HEAD MIME type was wrong")
        for path in ("/single.html", "/file-browser.html", "/arbitrary.txt"):
            check(request(port, "GET", path)[0] == 404,
                  "standalone demo exposed an adjacent/non-root path")

        list_options = {"directory": fixture_root, "glob": "*",
                        "recursive": False, "includeDirectories": True}
        for endpoint, options in (
                ("list", list_options),
                ("read", {"path": next(iter(payloads)), "offset": 0,
                          "length": preview_limit})):
            for authorization in (None, "Bearer deliberately-invalid"):
                denied_headers = {"Content-Type": "application/json"}
                if authorization is not None:
                    denied_headers["Authorization"] = authorization
                status, headers, body = request(
                    port, "POST", "/__zhapp/fs/v1/" + endpoint,
                    body=json.dumps(options).encode("utf-8"),
                    headers=denied_headers)
                check(status == 401,
                      "real demo gateway accepted missing/wrong authentication")

        def list_directory(directory):
            options = dict(list_options, directory=directory)
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                body=json.dumps(options).encode("utf-8"), headers=auth)
            check(status == 200, "demo directory listing failed: %s" % status)
            check(headers.get("content-type", "").startswith("application/x-ndjson"),
                  "demo directory listing was not NDJSON")
            records = [json.loads(line) for line in
                       body.decode("utf-8").splitlines() if line.strip()]
            check(records and records[-1] == {
                "type": "end", "count": len(records) - 1},
                "demo listing omitted/miscounted its final end record")
            entries = records[:-1]
            for entry in entries:
                check(entry.get("kind") in ("file", "directory") and
                      isinstance(entry.get("size"), int) and entry["size"] >= 0 and
                      entry.get("mtimeUtc") and
                      isinstance(entry.get("mtime"), int),
                      "demo listing returned invalid metadata")
                check(os.path.normcase(os.path.dirname(os.path.normpath(
                    entry["path"]))) == os.path.normcase(os.path.normpath(directory)),
                    "nonrecursive demo listing returned a descendant/outside path")
                check(os.path.basename(os.path.normpath(entry["path"])) == entry["name"],
                      "demo listing name/path did not round-trip")
            return entries

        original = list_directory(fixture_root)
        by_name = dict((entry["name"], entry) for entry in original)
        check(set(by_name) == set(os.listdir(fixture_root)) and
              len(by_name) == len(original),
              "demo listing omitted/duplicated a direct child")
        for directory in (nested, empty, unicode_dir):
            entry = by_name[os.path.basename(directory)]
            check(entry["kind"] == "directory", "demo omitted a directory entry")
            children = list_directory(entry["path"])
            check(set(child["name"] for child in children) == set(os.listdir(directory)),
                  "navigation into listed directory lost children")
            if directory == empty:
                check(children == [], "empty directory did not return an empty listing")
            parent = os.path.dirname(os.path.normpath(entry["path"]))
            returned = list_directory(parent)
            check(set(item["path"] for item in returned) ==
                  set(item["path"] for item in original),
                  "parent navigation did not return to the original directory")

        read_failures = []
        for path, expected in payloads.items():
            try:
                status, headers, body = request(
                    port, "POST", "/__zhapp/fs/v1/read",
                    body=json.dumps({"path": path, "offset": 0,
                                     "length": preview_limit}).encode("utf-8"),
                    headers=auth)
            except http.client.IncompleteRead as error:
                raise AssertionError("demo read truncated after %s bytes; process exit=%s" %
                                     (len(error.partial), process.poll()))
            if status != 200 or body != expected[:preview_limit]:
                read_failures.append("%s (status %s, requested %s, size %s)" %
                                     (os.path.basename(path), status,
                                      preview_limit, len(expected)))
                continue
            check(len(body) <= preview_limit,
                  "demo read exceeded its preview byte bound")
            check(headers.get("x-zhapp-size") == str(len(expected)),
                  "demo read omitted the original total file size")
            check(int(headers.get("content-length", "-1")) == len(body),
                  "demo read Content-Length did not describe returned bytes")
        check(not read_failures, "demo bounded reads failed: " + "; ".join(read_failures))

        # This is the demo's actual request: no length means read to EOF.
        # Verify the full 10 MiB, including a marker beyond the former cutoff.
        diagnostic_path = os.path.join(fixture_root, "diagnostic-10MiB.txt")
        for delay in (0, 0.1):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                body=json.dumps({"path": diagnostic_path, "offset": 0}).encode("utf-8"),
                headers=auth, read_delay=delay)
            check(status == 200 and body == diagnostic_payload and
                  body.endswith(diagnostic_tail),
                  "full 10 MiB diagnostic read was incomplete")
            check(headers.get("x-zhapp-size") == str(diagnostic_size) and
                  headers.get("content-length") == str(diagnostic_size),
                  "full diagnostic read returned incorrect size metadata")

        # Server guardrails remain explicit failures, never partial previews.
        over_limit_path = os.path.join(workdir, "over-read-limit.txt")
        with open(over_limit_path, "wb") as stream:
            stream.truncate(64 * 1024 * 1024 + 1)
        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/read",
            body=json.dumps({"path": over_limit_path, "offset": 0}).encode("utf-8"),
            headers=auth)
        check(status == 413 and json.loads(body.decode("utf-8"))["error"]["code"] == "read_limit",
              "over-limit full-file read was not rejected explicitly")

        # Give the server time to fill its send buffer before consuming data.
        # Inheriting the nonblocking listener mode used to truncate this read
        # on WSAEWOULDBLOCK rather than wait for the client to catch up.
        large_path = os.path.join(fixture_root, "large.bin")
        for attempt in range(3):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                body=json.dumps({"path": large_path, "length": preview_limit}).encode("utf-8"),
                headers=auth, read_delay=0.1)
            check(status == 200 and body == payloads[large_path][:preview_limit],
                  "backpressured file read was truncated")

        small_path = os.path.join(nested, "child.txt")
        small_payload = payloads[small_path]
        for offset in (2, len(small_payload)):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                body=json.dumps({"path": small_path, "offset": offset,
                                 "length": preview_limit}).encode("utf-8"),
                headers=auth)
            check(status == 200 and body == small_payload[offset:],
                  "bounded read did not stop at EOF from a nonzero offset")
            check(headers.get("x-zhapp-size") == str(len(small_payload)),
                  "offset read did not preserve total-size metadata")
        for options, expected_status in (
                ({"offset": len(small_payload) + 1, "length": 1}, 416),
                ({"offset": 0, "length": 1024 * 1024 * 1024}, 413)):
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                body=json.dumps(dict(options, path=small_path)).encode("utf-8"),
                headers=auth)
            check(status == expected_status,
                  "bounded read bypassed the offset/read-size limit")

        # Exercise the editor's replace contract on temporary fixtures only.
        # Confirmation belongs to the page; cancellation/no-dispatch is tested
        # by the JavaScript UI suite, not by direct gateway requests.
        edit_path = os.path.join(unicode_dir, "\u96ea caf\u00e9 #100% &.txt")
        encoded_edit_path = base64.urlsafe_b64encode(
            edit_path.encode("utf-8")).rstrip(b"=").decode("ascii")
        for authorization in (None, "Bearer deliberately-invalid"):
            denied_headers = {"Content-Type": "application/octet-stream",
                              "X-Zhapp-Path": encoded_edit_path,
                              "X-Zhapp-Write-Mode": "replace"}
            if authorization:
                denied_headers["Authorization"] = authorization
            status, headers, body = request(
                port, "PUT", "/__zhapp/fs/v1/write", body=b"must not be written",
                headers=denied_headers)
            check(status == 401, "editor write accepted missing/wrong authentication")
            with open(edit_path, "rb") as stream:
                check(stream.read() == payloads[edit_path],
                      "unauthorized editor write changed a file")

        edits = [
            (diagnostic_path, diagnostic_payload[:-len(diagnostic_tail)] + b"\nEDITED-DIAGNOSTIC-END\n"),
            (edit_path, b"\xef\xbb\xbf" + "Edited \u96ea caf\u00e9\r\nline two\r\n".encode("utf-8")),
            (edit_path, b"short\r\n"),  # Replacement must not leave an old tail.
            (edit_path, b""),
            (os.path.join(unicode_dir, "zero bytes.txt"), "no longer empty \u96ea\n".encode("utf-8")),
            (os.path.join(fixture_root, "hostile # & %.html"),
             b"<!doctype html><h1>Edited source</h1><script>not trusted</script>"),
        ]
        for target, edited in edits:
            write_headers = dict(auth)
            write_headers.update({
                "Content-Type": "application/octet-stream",
                "X-Zhapp-Path": base64.urlsafe_b64encode(
                    target.encode("utf-8")).rstrip(b"=").decode("ascii"),
                "X-Zhapp-Write-Mode": "replace",
            })
            status, headers, body = request(
                port, "PUT", "/__zhapp/fs/v1/write", body=edited,
                headers=write_headers)
            check(status == 200, "editor replacement failed: %s" % status)
            result = json.loads(body.decode("utf-8"))
            check(result["bytesWritten"] == len(edited) and
                  result["size"] == len(edited) and result["mtime"] >= 0,
                  "editor replacement returned invalid metadata")
            with open(target, "rb") as stream:
                check(stream.read() == edited, "edited bytes were not persisted exactly")
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                body=json.dumps({"path": target, "offset": 0}).encode("utf-8"),
                headers=auth)
            check(status == 200 and body == edited,
                  "saved file did not read back through the gateway")
            saved_entry = next(entry for entry in list_directory(os.path.dirname(target))
                               if entry["name"] == os.path.basename(target))
            check(saved_entry["size"] == len(edited),
                  "directory metadata did not reflect the edited file")
        check(not any(name.startswith(".zhapp-tmp-") for directory in
                      (fixture_root, unicode_dir) for name in os.listdir(directory)),
              "editor saves left temporary replacement files behind")
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


class _WNDCLASSW(ctypes.Structure):
    _fields_ = [("style", ctypes.c_uint),
                ("lpfnWndProc", ctypes.c_void_p),
                ("cbClsExtra", ctypes.c_int),
                ("cbWndExtra", ctypes.c_int),
                ("hInstance", ctypes.c_void_p),
                ("hIcon", ctypes.c_void_p),
                ("hCursor", ctypes.c_void_p),
                ("hbrBackground", ctypes.c_void_p),
                ("lpszMenuName", ctypes.c_wchar_p),
                ("lpszClassName", ctypes.c_wchar_p)]


class FakeBrowserWindow(object):
    """A top-level window that poses as a Chromium app window.

    zhapp recognizes its --app browser window by class name and title, so a
    plain window of class Chrome_WidgetWin_1 is enough to test the watch
    without a real browser.  It must be closed by the thread that made it.
    """
    CLASS_NAME = "Chrome_WidgetWin_1"
    _registered = [False]

    def __init__(self, title):
        user32 = ctypes.WinDLL("user32")
        kernel32 = ctypes.WinDLL("kernel32")
        kernel32.GetModuleHandleW.restype = ctypes.c_void_p
        kernel32.GetModuleHandleW.argtypes = [ctypes.c_wchar_p]
        instance = kernel32.GetModuleHandleW(None)
        if not FakeBrowserWindow._registered[0]:
            window_class = _WNDCLASSW()
            window_class.lpfnWndProc = ctypes.cast(
                user32.DefWindowProcW, ctypes.c_void_p).value
            window_class.hInstance = instance
            window_class.lpszClassName = FakeBrowserWindow.CLASS_NAME
            user32.RegisterClassW.argtypes = [ctypes.POINTER(_WNDCLASSW)]
            check(user32.RegisterClassW(ctypes.byref(window_class)),
                  "could not register the fake browser window class")
            FakeBrowserWindow._registered[0] = True
        user32.CreateWindowExW.restype = ctypes.c_void_p
        user32.CreateWindowExW.argtypes = [
            ctypes.c_ulong, ctypes.c_wchar_p, ctypes.c_wchar_p,
            ctypes.c_ulong, ctypes.c_int, ctypes.c_int, ctypes.c_int,
            ctypes.c_int, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
            ctypes.c_void_p]
        user32.DestroyWindow.argtypes = [ctypes.c_void_p]
        self._user32 = user32
        self.hwnd = user32.CreateWindowExW(
            0, FakeBrowserWindow.CLASS_NAME, title, 0x00CF0000,
            0, 0, 200, 100, None, None, instance, None)
        check(self.hwnd, "could not create the fake browser window")

    def close(self):
        if self.hwnd:
            self._user32.DestroyWindow(self.hwnd)
            self.hwnd = None


def start_window_watch_process(executable, content_path, workdir, name):
    """Start a copy of zhapp that arms the --app window watch at startup."""
    test_executable = os.path.join(workdir, name)
    ready_path = os.path.join(workdir, name + ".ready")
    shutil.copy2(executable, test_executable)
    environment = dict(os.environ)
    environment["ZHAPP_TEST_WATCH_WINDOW"] = "1"
    process = subprocess.Popen(
        [test_executable, content_path, "--no-browser", "--port", "0",
         "--ready-file", ready_path, "--idle-timeout", "120"],
        cwd=workdir, env=environment,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    wait_for_ready(ready_path, process)
    return process, ready_path, test_executable


def wait_for_process_exit(process, seconds):
    deadline = time.time() + seconds
    while time.time() < deadline and process.poll() is None:
        time.sleep(0.1)
    return process.poll() is not None


def run_window_watch_test(executable, workdir):
    """Verify the best-effort --app window watch ends the server promptly."""
    log_path = os.path.join(workdir, "zhapp-shutdown.log")
    tag = "zhapp watch %d" % os.getpid()
    archive_path = os.path.join(workdir, "watch-archive.zhapp")
    single_path = os.path.join(workdir, "watch-single.html")
    make_archive(archive_path,
                 "<!doctype html><title>%s archive</title>" % tag)
    make_html(single_path,
              "<!doctype html>\n<title>\n  %s single &amp; more\n</title>" % tag)

    def run_case(label, content_path, window_title, preexisting=False,
                 stranger=False):
        name = "zhapp-watch-test.exe"
        if os.path.exists(log_path):
            os.unlink(log_path)
        old = FakeBrowserWindow(window_title) if preexisting else None
        process = ready_path = test_executable = None
        windows = []
        try:
            process, ready_path, test_executable = \
                start_window_watch_process(executable, content_path,
                                           workdir, name)
            time.sleep(1.5)
            if old is not None:
                # A window that matched before launch belongs to something
                # else and must never be adopted.
                old.close()
                time.sleep(3.5)
                check(process.poll() is None,
                      "%s: a pre-existing window was adopted" % label)
            if stranger:
                other = FakeBrowserWindow("unrelated window title")
                windows.append(other)
                time.sleep(2.5)
                other.close()
                time.sleep(3.5)
                check(process.poll() is None,
                      "%s: an unrelated window was adopted" % label)
                return
            ours = FakeBrowserWindow(window_title)
            windows.append(ours)
            time.sleep(2.5)
            check(process.poll() is None,
                  "%s: server exited while its window was open" % label)
            ours.close()
            check(wait_for_process_exit(process, 8),
                  "%s: closing the window did not stop the server" % label)
            check(os.path.isfile(log_path),
                  "%s: no shutdown log was written" % label)
            with open(log_path, "r", encoding="ascii") as stream:
                records = [line for line in stream.read().splitlines()
                           if line.startswith("event=SHUTDOWN ")]
            check(records and "reason=window-gone" in records[-1],
                  "%s: shutdown reason was not window-gone" % label)
        finally:
            for window in windows:
                window.close()
            if old is not None:
                old.close()
            stop_process(process, "run_window_watch_test " + label)
            for path in (ready_path, test_executable, log_path):
                if path and os.path.exists(path):
                    os.unlink(path)

    run_case("archive title", archive_path, tag + " archive - Fake Browser")
    run_case("single file title with entity", single_path,
             tag + " single & more")
    run_case("pre-existing window ignored", archive_path,
             tag + " archive - Fake Browser", preexisting=True)
    run_case("unrelated window ignored", archive_path,
             tag + " archive - Fake Browser", stranger=True)


def run_window_marker_test(executable, workdir):
    """Verify exact window identification via GET /__zhapp/window?id=."""
    log_path = os.path.join(workdir, "zhapp-shutdown.log")

    def launch(name, hook, titled=True):
        test_executable = os.path.join(workdir, name)
        ready_path = os.path.join(workdir, name + ".ready")
        content = os.path.join(workdir, name + ".zhapp")
        if os.path.exists(test_executable):
            os.unlink(test_executable)
        shutil.copy2(executable, test_executable)
        environment = dict(os.environ)
        if hook:
            environment["ZHAPP_TEST_WATCH_WINDOW"] = "1"
        else:
            environment.pop("ZHAPP_TEST_WATCH_WINDOW", None)
        # The content title is unrelated to every marker below, so the
        # title sniffer can never be what finds a marker window.
        if titled:
            make_archive(content,
                         "<!doctype html><title>unrelated content %s</title>"
                         % name)
        else:
            make_archive(content, "<!doctype html><p>no title here</p>")
        process = subprocess.Popen(
            [test_executable, content, "--no-browser", "--port", "0",
             "--ready-file", ready_path, "--idle-timeout", "120"],
            cwd=workdir, env=environment,
            creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        url = wait_for_ready(ready_path, process)
        return (process, ready_path, test_executable, content,
                split_url(url), token_from_url(url))

    def teardown(process, paths, context):
        stop_process(process, context)
        for path in paths:
            if path and os.path.exists(path):
                os.unlink(path)

    def check_window_gone(case):
        check(os.path.isfile(log_path),
              "%s: no shutdown log was written" % case)
        with open(log_path, "r", encoding="ascii") as stream:
            records = [line for line in stream.read().splitlines()
                       if line.startswith("event=SHUTDOWN ")]
        check(records and "reason=window-gone" in records[-1],
              "%s: shutdown reason was not window-gone" % case)

    # WM2, WM3, WM4 share one armed process; nothing is adopted there.
    marker_a = "zhapp-marker-a-%d" % os.getpid()
    process, ready_path, test_exe, content, port, token = \
        launch("zhapp-marker-a.exe", True)
    try:
        auth = {"Authorization": "Bearer " + token}
        target = "/__zhapp/window?id=" + marker_a

        # WM2: a marker that never appears answers not-found after the
        # ~1.5 s server-side wait, and the server stays alive.
        started = time.time()
        status, headers, body = request(port, "GET", target, headers=auth)
        elapsed = time.time() - started
        check(status == 200, "WM2 status was %s" % status)
        check(json.loads(body.decode("utf-8")) ==
              {"matched": False, "reason": "not-found"},
              "WM2 body was %r" % body)
        check(1.0 <= elapsed <= 5.0,
              "WM2 answered in %.2fs, outside the 1-5 s window" % elapsed)
        check(headers.get("cache-control") == "no-store",
              "WM2 response was cacheable")
        check(headers.get("content-type", "").startswith("application/json"),
              "WM2 response was not JSON")
        check(process.poll() is None,
              "WM2: the server exited after a not-found lookup")

        # WM3: a stranger window neither matches nor gets adopted.
        stranger = FakeBrowserWindow("unrelated window title")
        try:
            status, headers, body = request(port, "GET", target,
                                            headers=auth)
            check(status == 200 and
                  json.loads(body.decode("utf-8")) ==
                  {"matched": False, "reason": "not-found"},
                  "WM3 matched a stranger window: %s %r" % (status, body))
            stranger.close()
            time.sleep(3.5)
            check(process.poll() is None,
                  "WM3: an unrelated window was adopted")
        finally:
            stranger.close()

        # WM4: authentication, marker validation, and method gating.
        check(request(port, "GET", target)[0] == 401,
              "WM4 accepted a missing token")
        check(request(port, "GET", target,
                      headers={"Authorization": "Bearer [REDACTED]"})[0] == 401,
              "WM4 accepted an invalid token")
        for bad in ("/__zhapp/window", "/__zhapp/window?",
                    "/__zhapp/window?x=1",
                    "/__zhapp/window?id=zhapp-abc",
                    "/__zhapp/window?id=zhapp-abc!def123456",
                    "/__zhapp/window?id=zhapp-abc%20def1234",
                    "/__zhapp/window?id=nomatch-marker-1234"):
            status, headers, body = request(port, "GET", bad, headers=auth)
            check(status == 400, "WM4 accepted %s: %s" % (bad, status))
        check(request(port, "POST", target, body=b"",
                      headers=auth)[0] == 405,
              "WM4 accepted POST")
        check(request(port, "HEAD", target, headers=auth)[0] == 405,
              "WM4 accepted HEAD")
    finally:
        teardown(process, (ready_path, test_exe, content, log_path),
                 "run_window_marker_test WM2-WM4")

    # WM1: a marker window is matched and adopted; closing it ends the
    # server promptly with reason=window-gone.
    if os.path.exists(log_path):
        os.unlink(log_path)
    marker_b = "zhapp-marker-b-%d" % os.getpid()
    process, ready_path, test_exe, content, port, token = \
        launch("zhapp-marker-b.exe", True)
    windows = []
    try:
        auth = {"Authorization": "Bearer " + token}
        time.sleep(1.5)
        ours = FakeBrowserWindow(marker_b + " - Fake Browser")
        windows.append(ours)
        started = time.time()
        status, headers, body = request(
            port, "GET", "/__zhapp/window?id=" + marker_b, headers=auth)
        check(status == 200 and
              json.loads(body.decode("utf-8")) == {"matched": True},
              "WM1 was not matched: %s %r" % (status, body))
        check(time.time() - started < 1.0,
              "WM1: a present window was not matched immediately")
        time.sleep(2.5)
        check(process.poll() is None,
              "WM1: the server exited while its window was open")
        ours.close()
        check(wait_for_process_exit(process, 8),
              "WM1: closing the window did not stop the server")
        check_window_gone("WM1")
    finally:
        for window in windows:
            window.close()
        teardown(process, (ready_path, test_exe, content, log_path),
                 "run_window_marker_test WM1")

    # WM7: title-less content still identifies by marker (the sniffer
    # has nothing to scan for, so only the marker path can adopt).
    if os.path.exists(log_path):
        os.unlink(log_path)
    marker_e = "zhapp-marker-e-%d" % os.getpid()
    process, ready_path, test_exe, content, port, token = \
        launch("zhapp-marker-e.exe", True, titled=False)
    windows = []
    try:
        auth = {"Authorization": "Bearer " + token}
        time.sleep(1.5)
        ours = FakeBrowserWindow(marker_e + " - Fake Browser")
        windows.append(ours)
        status, headers, body = request(
            port, "GET", "/__zhapp/window?id=" + marker_e, headers=auth)
        check(status == 200 and
              json.loads(body.decode("utf-8")) == {"matched": True},
              "WM7 was not matched: %s %r" % (status, body))
        time.sleep(2.5)
        check(process.poll() is None,
              "WM7: the server exited while its window was open")
        ours.close()
        check(wait_for_process_exit(process, 8),
              "WM7: closing the window did not stop the server")
        check_window_gone("WM7")
    finally:
        for window in windows:
            window.close()
        teardown(process, (ready_path, test_exe, content, log_path),
                 "run_window_marker_test WM7")

    # WM5: without the watch hook the route answers disabled and adopts
    # nothing, even for a window titled with the marker.
    marker_c = "zhapp-marker-c-%d" % os.getpid()
    process, ready_path, test_exe, content, port, token = \
        launch("zhapp-marker-c.exe", False)
    try:
        auth = {"Authorization": "Bearer " + token}
        started = time.time()
        status, headers, body = request(
            port, "GET", "/__zhapp/window?id=" + marker_c, headers=auth)
        check(status == 200 and
              json.loads(body.decode("utf-8")) ==
              {"matched": False, "reason": "disabled"},
              "WM5 was not disabled: %s %r" % (status, body))
        check(time.time() - started < 1.0,
              "WM5 did not answer immediately")
        adopted = FakeBrowserWindow(marker_c + " - Fake Browser")
        try:
            time.sleep(2.5)
            adopted.close()
            time.sleep(3.5)
            check(process.poll() is None,
                  "WM5: a disabled session adopted a window")
        finally:
            adopted.close()
    finally:
        teardown(process, (ready_path, test_exe, content, log_path),
                 "run_window_marker_test WM5")

    # WM6: a window appearing ~400 ms after the request is sent still
    # matches, proving the server-side retry loop; it is adopted, so
    # closing it ends the server. The fake window is created and
    # destroyed by its worker thread.
    if os.path.exists(log_path):
        os.unlink(log_path)
    marker_d = "zhapp-marker-d-%d" % os.getpid()
    process, ready_path, test_exe, content, port, token = \
        launch("zhapp-marker-d.exe", True)
    try:
        auth = {"Authorization": "Bearer " + token}
        holder = {}

        def late_window():
            time.sleep(0.4)
            holder["window"] = FakeBrowserWindow(marker_d + " - Fake Browser")
            time.sleep(3.0)
            holder["window"].close()

        worker = threading.Thread(target=late_window)
        worker.start()
        try:
            started = time.time()
            status, headers, body = request(
                port, "GET", "/__zhapp/window?id=" + marker_d, headers=auth)
            elapsed = time.time() - started
            check(status == 200 and
                  json.loads(body.decode("utf-8")) == {"matched": True},
                  "WM6 was not matched: %s %r" % (status, body))
            check(0.2 <= elapsed <= 1.2,
                  "WM6 matched in %.2fs, which proves no retry" % elapsed)
            worker.join(timeout=10)
            check(wait_for_process_exit(process, 8),
                  "WM6: closing the late window did not stop the server")
            check_window_gone("WM6")
        finally:
            worker.join(timeout=10)
            if "window" in holder:
                holder["window"].close()
    finally:
        teardown(process, (ready_path, test_exe, content, log_path),
                 "run_window_marker_test WM6")


def run_stream_test(executable, archive_path, workdir):
    """Ranged GET/HEAD media stream with its token in the query string."""
    def encode_path(path):
        return base64.urlsafe_b64encode(
            path.encode("utf-8")).rstrip(b"=").decode("ascii")

    payload = bytes(bytearray(range(256))) * 4
    check(len(payload) == 1024, "stream fixture must be 1024 bytes")
    media = os.path.join(workdir, "stream-clip.mp4")
    with open(media, "wb") as stream:
        stream.write(payload)
    mime_cases = {
        "a.mp4": "video/mp4",
        "a.m4v": "video/x-m4v",
        "a.webm": "video/webm",
        "a.mp3": "audio/mpeg",
        "a.m4a": "audio/mp4",
        "a.wav": "audio/wav",
        "a.ogg": "audio/ogg",
        "a.flac": "audio/flac",
        "a.bin": "application/octet-stream",
        "a": "application/octet-stream",
    }
    mime_paths = {}
    for name in mime_cases:
        path = os.path.join(workdir, "stream-mime-" + name)
        with open(path, "wb") as stream:
            stream.write(b"x" * 32)
        mime_paths[name] = path

    ready_path = os.path.join(workdir, "stream-ready-%d.txt" % os.getpid())
    command = [executable, archive_path, "--no-browser",
               "--port", "0", "--ready-file", ready_path,
               "--idle-timeout", "120"]
    process = subprocess.Popen(
        command, cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        launch_url = wait_for_ready(ready_path, process)
        port = split_url(launch_url)
        token = token_from_url(launch_url)
        auth = {"Authorization": "Bearer " + token}

        def stream_target(path, stamp=token):
            return "/__zhapp/fs/v1/stream?t=%s&p=%s" % (
                stamp, encode_path(path))

        # t1: whole file, no Authorization header, token only in the query.
        target = stream_target(media)
        status, headers, body = request(port, "GET", target)
        check(status == 200, "stream whole-file status was %s" % status)
        check(headers.get("content-type") == "video/mp4",
              "stream whole-file MIME type was %r" %
              headers.get("content-type"))
        check(headers.get("content-length") == str(len(payload)),
              "stream whole-file Content-Length was %r" %
              headers.get("content-length"))
        check(headers.get("accept-ranges") == "bytes",
              "stream whole-file omitted Accept-Ranges")
        check(headers.get("x-content-type-options") == "nosniff",
              "stream whole-file omitted nosniff")
        check("content-range" not in headers,
              "stream 200 must not send Content-Range")
        check(body == payload, "stream whole-file bytes differed")

        for name, mime in mime_cases.items():
            status, headers, body = request(
                port, "GET", stream_target(mime_paths[name]))
            check(status == 200 and
                  headers.get("content-type") == mime and body == b"x" * 32,
                  "stream MIME type for %s was %r" %
                  (name, headers.get("content-type")))

        # t2: single ranges.
        status, headers, body = request(
            port, "GET", target, headers={"Range": "bytes=0-"})
        check(status == 206, "stream bytes=0- status was %s" % status)
        check(headers.get("content-range") == "bytes 0-1023/1024",
              "stream bytes=0- Content-Range was %r" %
              headers.get("content-range"))
        check(headers.get("content-length") == "1024" and body == payload,
              "stream bytes=0- body differed")
        status, headers, body = request(
            port, "GET", target, headers={"Range": "bytes=10-19"})
        check(status == 206 and
              headers.get("content-range") == "bytes 10-19/1024" and
              headers.get("content-length") == "10" and
              body == payload[10:20],
              "stream middle range misreported: %s %r" %
              (status, headers.get("content-range")))
        status, headers, body = request(
            port, "GET", target, headers={"Range": "bytes=100-"})
        check(status == 206 and
              headers.get("content-range") == "bytes 100-1023/1024" and
              body == payload[100:],
              "stream open-ended range misreported: %s %r" %
              (status, headers.get("content-range")))
        status, headers, body = request(
            port, "GET", target, headers={"Range": "bytes=-16"})
        check(status == 206 and
              headers.get("content-range") == "bytes 1008-1023/1024" and
              body == payload[-16:],
              "stream suffix range misreported: %s %r" %
              (status, headers.get("content-range")))
        status, headers, body = request(
            port, "GET", target, headers={"Range": "bytes=0-999999"})
        check(status == 206 and
              headers.get("content-range") == "bytes 0-1023/1024" and
              body == payload,
              "stream clamped range misreported: %s %r" %
              (status, headers.get("content-range")))
        # Multi-range is answered as a whole file (documented choice).
        status, headers, body = request(
            port, "GET", target, headers={"Range": "bytes=0-4,10-20"})
        check(status == 200 and body == payload,
              "stream multi-range was not answered as a whole file: %s" %
              status)

        # t3: past EOF.
        for range_value in ("bytes=1024-", "bytes=999999-9999999",
                            "bytes=10-5", "bytes=-0"):
            status, headers, body = request(
                port, "GET", target, headers={"Range": range_value})
            check(status == 416,
                  "stream range %s was not 416: %s" % (range_value, status))
            check(headers.get("content-range") == "bytes */1024",
                  "stream 416 Content-Range was %r" %
                  headers.get("content-range"))
            check(body == b"", "stream 416 returned a body")

        # t4: missing or wrong query token is 401, never 403 or 200.
        check(request(port, "GET",
                      "/__zhapp/fs/v1/stream?p=" + encode_path(media))[0] == 401,
              "stream accepted a missing token")
        check(request(port, "GET", stream_target(media, "BAD"))[0] == 401,
              "stream accepted a wrong token")
        check(request(port, "GET",
                      "/__zhapp/fs/v1/stream?t=" + token)[0] == 400,
              "stream accepted a missing path")
        check(request(port, "GET", target, headers=auth)[0] == 200,
              "stream with both query token and bearer failed")
        check(request(port, "POST", target, headers=auth)[0] == 405,
              "stream accepted POST")
        check(request(port, "GET", stream_target(workdir))[0] == 400,
              "stream accepted a directory")

        # t5: every other gateway route still needs the bearer header and
        # rejects a query token (401 without bearer, 404 with bearer+query).
        query_suffix = "?t=" + token
        json_headers = {"Content-Type": "application/json"}
        bearer_json = dict(json_headers)
        bearer_json["Authorization"] = "Bearer " + token
        regression = (
            ("POST", "/__zhapp/fs/v1/read",
             json.dumps({"path": media}).encode("utf-8"), json_headers),
            ("POST", "/__zhapp/fs/v1/list",
             json.dumps({"directory": workdir}).encode("utf-8"), json_headers),
            ("POST", "/__zhapp/fs/v1/mkdir",
             json.dumps({"path": os.path.join(workdir, "stream-nope")}).encode(),
             json_headers),
        )
        for method, route, body, headers in regression:
            check(request(port, method, route + query_suffix, body=body,
                          headers=headers)[0] == 401,
                  "%s accepted a query token without a bearer header" % route)
            check(request(port, method, route + query_suffix, body=body,
                          headers=bearer_json)[0] == 404,
                  "%s accepted a query token with a bearer header" % route)
        write_headers = {"Content-Type": "application/octet-stream",
                         "X-Zhapp-Path": encode_path(
                             os.path.join(workdir, "stream-nope.txt")),
                         "X-Zhapp-Write-Mode": "replace"}
        bearer_write = dict(write_headers)
        bearer_write["Authorization"] = "Bearer " + token
        check(request(port, "PUT", "/__zhapp/fs/v1/write" + query_suffix,
                      body=b"no", headers=write_headers)[0] == 401,
              "write accepted a query token without a bearer header")
        check(request(port, "PUT", "/__zhapp/fs/v1/write" + query_suffix,
                      body=b"no", headers=bearer_write)[0] == 404,
              "write accepted a query token with a bearer header")
        check(request(port, "GET", "/__zhapp/fs/v1/stream",
                      headers=auth)[0] == 401,
              "stream accepted a bearer header without a query token")

        # t6: HEAD sends headers with no body.
        status, headers, body = request(port, "HEAD", target)
        check(status == 200 and body == b"" and
              headers.get("content-length") == str(len(payload)) and
              headers.get("content-type") == "video/mp4",
              "stream HEAD omitted headers or returned a body")
        status, headers, body = request(
            port, "HEAD", target, headers={"Range": "bytes=10-19"})
        check(status == 206 and body == b"" and
              headers.get("content-range") == "bytes 10-19/1024" and
              headers.get("content-length") == "10",
              "stream HEAD with a range misreported")

        # t7: an over-long target is 414, and the server survives it.
        oversize = "/__zhapp/fs/v1/stream?t=%s&p=%s" % (token, "A" * 3000)
        check(request(port, "GET", oversize)[0] == 414,
              "stream did not reject an over-long target with 414")
        check(request(port, "GET", target)[0] == 200,
              "server did not survive the 414 rejection")
    finally:
        stop_process(process, "run_stream_test")
        if os.path.exists(ready_path):
            os.unlink(ready_path)

    # t4 (403 half): a valid token without a read grant refuses per request.
    # A fresh archive identity keeps the persisted grant from the run above
    # from satisfying this launch.
    denied_archive = os.path.join(workdir, "stream-deny-%d.zhapp" % os.getpid())
    make_archive(denied_archive,
                 "<!doctype html><title>stream deny %d</title>" % os.getpid())
    denied_ready = os.path.join(workdir, "stream-deny-ready-%d.txt" % os.getpid())
    denied_env = os.environ.copy()
    denied_env.pop("ZHAPP_TEST_AUTO_GRANT", None)
    denied_env["ZHAPP_TEST_AUTO_DENY"] = "1"
    denied = subprocess.Popen(
        [executable, denied_archive, "--no-browser", "--port", "0",
         "--ready-file", denied_ready, "--idle-timeout", "120"],
        cwd=workdir, env=denied_env,
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        denied_url = wait_for_ready(denied_ready, denied)
        denied_port = split_url(denied_url)
        denied_token = token_from_url(denied_url)
        denied_target = "/__zhapp/fs/v1/stream?t=%s&p=%s" % (
            denied_token, encode_path(media))
        for attempt in range(2):
            status, headers, body = request(denied_port, "GET", denied_target)
            check(status == 403,
                  "stream without a read grant was not 403: %s" % status)
            check(json.loads(body.decode("utf-8"))["error"]["code"] ==
                  "permission_required",
                  "stream 403 had the wrong code: %r" % body)
    finally:
        stop_process(denied, "run_stream_test denied")
        for path in (denied_ready, denied_archive):
            if os.path.exists(path):
                os.unlink(path)

    # t8: the stream query (token and path) never lands in debug.log.
    log_exe = os.path.join(workdir, "zhapp-stream-log-test.exe")
    log_ready = os.path.join(workdir, "stream-log-ready-%d.txt" % os.getpid())
    log_path = os.path.join(workdir, "debug.log")
    last_path = os.path.join(workdir, "debug.last.log")
    shutil.copy2(executable, log_exe)
    logged = subprocess.Popen(
        [log_exe, archive_path, "--no-browser", "--port", "0",
         "--ready-file", log_ready, "--idle-timeout", "120"],
        cwd=workdir,
        env=dict(os.environ, ZHAPP_TEST_AUTO_GRANT="1"),
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
    try:
        logged_url = wait_for_ready(log_ready, logged)
        logged_port = split_url(logged_url)
        logged_token = token_from_url(logged_url)
        logged_target = "/__zhapp/fs/v1/stream?t=%s&p=%s" % (
            logged_token, encode_path(media))
        check(request(logged_port, "GET", logged_target)[0] == 200,
              "log-probe stream request failed")
        time.sleep(1.2)
        for candidate in (log_path, last_path):
            if os.path.isfile(candidate):
                with open(candidate, "rb") as stream:
                    content = stream.read().decode("utf-8", "replace")
                check(logged_token not in content,
                      "stream token leaked into %s" %
                      os.path.basename(candidate))
                check(encode_path(media) not in content,
                      "stream path leaked into %s" %
                      os.path.basename(candidate))
        check(os.path.isfile(log_path),
              "stream log probe wrote no debug.log to inspect")
    finally:
        stop_process(logged, "run_stream_test log")
        for path in (log_ready, log_exe, log_path, last_path):
            if os.path.exists(path):
                os.unlink(path)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default=os.path.join("..", "zhapp.exe"),
                        help="path to the built zhapp.exe")
    parser.add_argument("--only", default="",
                        help="run only the tests whose name contains this text "
                             "(e.g. --only gateway)")
    parser.add_argument("--file-manager", action="store_true",
                        help="expect the ZHAPP_FILE_MANAGER=1 routes and "
                             "capabilities instead of asserting their absence")
    args = parser.parse_args()
    executable = os.path.abspath(args.exe)
    check(os.path.isfile(executable), "executable not found: %s" % executable)
    mode = "flag" if args.file_manager else "base"

    def selected(name):
        return not args.only or args.only.lower() in name.lower()

    workdir = tempfile.mkdtemp(prefix="zhapp-test-")
    try:
        archive_path = os.path.join(workdir, "sample.zhapp")
        make_archive(archive_path, "<!doctype html><title>zhapp test page</title>")
        # Third element pins a step to one configuration; None runs in both.
        steps = [
            ("run_one", lambda: run_one(executable, archive_path, workdir), None),
            ("application_arguments",
             lambda: run_application_arguments_test(executable, archive_path, workdir), None),
            ("gateway", lambda: run_gateway_test(executable, archive_path, workdir,
                                               args.file_manager), None),
            ("gateway_preamble",
             lambda: run_gateway_preamble_test(executable, archive_path, workdir,
                                              args.file_manager), None),
            ("stream",
             lambda: run_stream_test(executable, archive_path, workdir), None),
            ("copy_streaming",
             lambda: run_copy_streaming_test(executable, archive_path, workdir), None),
            ("list_streaming",
             lambda: run_list_streaming_test(executable, archive_path, workdir), None),
            ("list_warning",
             lambda: run_list_warning_test(executable, archive_path, workdir), None),
            ("recycle_bin",
             lambda: run_recycle_bin_test(executable, archive_path, workdir), None),
            ("storage",
             lambda: run_storage_test(executable, archive_path,
                                      os.path.join(workdir, "sample.storage"), workdir), None),
            ("clipboard",
             lambda: run_clipboard_test(executable, archive_path, workdir), None),
            ("permission_manifest",
             lambda: run_permission_manifest_test(executable, workdir), None),
            ("permission_manifest_denial",
             lambda: run_permission_manifest_denial_test(executable, workdir), None),
            ("bare_permission_manifest",
             lambda: run_bare_permission_manifest_test(executable, workdir), None),
            ("allow_flag",
             lambda: run_allow_flag_test(executable, workdir,
                                         args.file_manager), None),
            ("resume", lambda: run_resume_test(executable, archive_path, workdir), None),
            ("idle", lambda: run_idle_test(executable, archive_path, workdir), None),
            ("shutdown_log", lambda: run_shutdown_log_test(executable, archive_path, workdir), None),
            ("wm_close_shutdown_log",
             lambda: run_wm_close_shutdown_log_test(executable, archive_path, workdir), None),
            ("shutdown_api",
             lambda: run_shutdown_api_test(executable, archive_path, workdir), None),
            ("window_watch", lambda: run_window_watch_test(executable, workdir), None),
            ("window_marker", lambda: run_window_marker_test(executable, workdir), None),
            ("resume_grace", lambda: run_resume_grace_test(executable, archive_path, workdir), None),
            ("keepalive", lambda: run_keepalive_test(executable, archive_path, workdir), None),
            ("single_file_html",
             lambda: run_single_file(
                 executable, make_html_file(workdir, "sample.html"), workdir), None),
            ("single_file_htm",
             lambda: run_single_file(
                 executable, make_html_file(workdir, "sample.htm"), workdir), None),
            ("single_file_happ",
             lambda: run_single_file(
                 executable, make_html_file(workdir, "sample.happ"), workdir), None),
            ("file_browser_demo", lambda: run_file_browser_demo(executable, workdir), None),
            ("flag_routes_absent",
             lambda: run_flag_routes_absent_test(executable, archive_path, workdir), "base"),
            ("drives",
             lambda: run_drives_test(executable, archive_path, workdir), "flag"),
            ("host",
             lambda: run_host_test(executable, archive_path, workdir), "flag"),
            ("permissions",
             lambda: run_permissions_test(executable, archive_path, workdir,
                                          args.file_manager), None),
            ("capabilities",
             lambda: run_capabilities_test(executable, workdir), "flag"),
            ("recycle_subst",
             lambda: run_recycle_subst_test(executable, archive_path, workdir), "flag"),
            ("delete",
             lambda: run_delete_test(executable, archive_path, workdir), "flag"),
            ("bin",
             lambda: run_bin_test(executable, archive_path, workdir), "flag"),
            ("exec",
             lambda: run_exec_test(executable, archive_path, workdir), "flag"),
        ]
        ran = 0
        for name, step, only in steps:
            if not selected(name):
                continue
            if only is not None and only != mode:
                continue
            ran += 1
            print("DIAG step start: %s" % name, file=sys.stderr)
            try:
                step()
            except AssertionError as error:
                report_failure(name, "contract", error)
                raise
            except Exception as error:
                report_failure(name, "harness", error)
                raise
            print("DIAG step done: %s" % name, file=sys.stderr)
        check(ran, "no functional test matched --only %r" % args.only)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
    print("zhapp functional tests passed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (AssertionError, HarnessError, OSError, socket.error) as error:
        if not _REPORTED:
            # Failed before/between steps (no per-step verdict printed yet).
            kind = "contract" if isinstance(error, AssertionError) else "harness"
            report_failure("<startup>", kind, error)
        sys.exit(1)
    except Exception as error:
        if not _REPORTED:
            report_failure("<startup>", "harness", error)
        raise
