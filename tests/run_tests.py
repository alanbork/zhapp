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
import zipfile


def check(condition, message):
    if not condition:
        raise AssertionError(message)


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


def make_permission_archive(path, marker):
    with zipfile.ZipFile(path, "w", allowZip64=False) as archive:
        archive.writestr("site/index.html",
                         b"<!doctype html><title>permission manifest</title>")
        archive.writestr("site/index.permissions",
                         ("# " + marker + "\n"
                          "read=true\nwrite=true\n"
                          "scope=content_folder\n").encode("ascii"))


def make_html(path, text):
    with open(path, "w", encoding="utf-8", newline="") as stream:
        stream.write(text)


def wait_for_ready(path, process, timeout=10.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if os.path.exists(path):
            with open(path, "r", encoding="ascii") as stream:
                url = stream.read().strip()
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


def request(port, method, path, body=None, headers=None, read_delay=0):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    request_headers = {"Connection": "close"}
    if headers:
        request_headers.update(headers)
    connection.request(method, path, body=body, headers=request_headers)
    response = connection.getresponse()
    if read_delay:
        time.sleep(read_delay)
    body = response.read()
    headers = dict((key.lower(), value) for key, value in response.getheaders())
    status = response.status
    connection.close()
    return status, headers, body


def stop_process(process):
    if process is None:
        return
    if process.poll() is None:
        # TerminateProcess bypasses WM_CLOSE, C++ destructors, and the tray
        # cleanup path.  Ask the hidden tray window to shut down normally so
        # the test suite does not manufacture stale notification icons.
        user32 = getattr(ctypes, "windll", None)
        window = find_process_window(process) if user32 else None
        if window is not None:
            user32.user32.PostMessageW(window, 0x0010, 0, 0)  # WM_CLOSE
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
            process.terminate()
        try:
            process.wait(timeout=5)
        except TypeError:
            process.wait()
        except subprocess.TimeoutExpired:
            if hasattr(process, "kill"):
                process.kill()
            process.wait()


def find_process_window(process):
    """Return the top-level hidden window owned by a process, if any."""
    user32 = ctypes.windll.user32
    callback_type = ctypes.WINFUNCTYPE(ctypes.c_bool,
                                       ctypes.c_void_p, ctypes.c_void_p)
    window = [None]

    def inspect_window(hwnd, unused):
        process_id = ctypes.c_ulong()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(process_id))
        if process_id.value == process.pid:
            window[0] = hwnd
            return False
        return True

    callback = callback_type(inspect_window)
    user32.EnumWindows(callback, 0)
    return window[0]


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


def run_gateway_test(executable, archive_path, workdir):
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

        # The mutation surface is deliberately finite: recycle is the
        # destructive-looking operation, and there is no permanent-delete
        # route. Keep this assertion separate from the directory coverage so
        # a stale executable still reports the route-policy result.
        mutation_headers = dict(auth)
        mutation_headers["Content-Type"] = "application/json"
        delete_body = json.dumps({
            "path": os.path.join(workdir, "must-not-delete")
        }).encode("utf-8")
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

        status, headers, body = request(
            port, "POST", "/__zhapp/fs/v1/recycle",
            body=json.dumps({"source": mutation_copy_dir}).encode("utf-8"),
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
            body=json.dumps({"source": mutation_trash}).encode("utf-8"),
            headers=mutation_headers)
        check(status == 200 and not os.path.exists(mutation_trash),
              "filesystem recycle did not remove the source from its directory: status=%s body=%r exists=%s" %
              (status, body, os.path.exists(mutation_trash)))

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
    finally:
        stop_process(process)
        if os.path.exists(ready_path):
            os.unlink(ready_path)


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
                      isinstance(entry.get("mtimeUnixMs"), int),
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
                  result["size"] == len(edited) and result["mtimeUnixMs"] >= 0,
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


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--exe", default=os.path.join("..", "zhapp.exe"),
                        help="path to the built zhapp.exe")
    args = parser.parse_args()
    executable = os.path.abspath(args.exe)
    check(os.path.isfile(executable), "executable not found: %s" % executable)

    workdir = tempfile.mkdtemp(prefix="zhapp-test-")
    try:
        archive_path = os.path.join(workdir, "sample.zhapp")
        make_archive(archive_path, "<!doctype html><title>zhapp test page</title>")
        run_one(executable, archive_path, workdir)
        run_gateway_test(executable, archive_path, workdir)
        run_permission_manifest_test(executable, workdir)
        run_bare_permission_manifest_test(executable, workdir)
        run_resume_test(executable, archive_path, workdir)
        run_idle_test(executable, archive_path, workdir)
        run_shutdown_log_test(executable, archive_path, workdir)
        run_resume_grace_test(executable, archive_path, workdir)
        run_keepalive_test(executable, archive_path, workdir)
        html_path = os.path.join(workdir, "sample.html")
        make_html(html_path, "<!doctype html><title>single file</title>")
        run_single_file(executable, html_path, workdir)
        htm_path = os.path.join(workdir, "sample.htm")
        make_html(htm_path, "<!doctype html><title>single file</title>")
        run_single_file(executable, htm_path, workdir)
        run_file_browser_demo(executable, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)
    print("zhapp functional tests passed")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (AssertionError, OSError, socket.error) as error:
        print("zhapp functional tests FAILED: %s" % error, file=sys.stderr)
        sys.exit(1)
