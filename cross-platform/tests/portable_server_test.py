#!/usr/bin/env python3
"""Offline smoke test for the portable Tk/HTTP implementation."""

import base64
import ctypes
import http.client
import json
import os
import subprocess
import sys
import tempfile
import time
import zipfile


ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def check(condition, message):
    if not condition:
        raise AssertionError(message)


def request(port, method, path, body=None, headers=None):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    request_headers = {"Connection": "close"}
    if headers:
        request_headers.update(headers)
    connection.request(method, path, body=body, headers=request_headers)
    response = connection.getresponse()
    data = response.read()
    result = (response.status, dict(response.getheaders()), data)
    connection.close()
    return result


def wait_for_server(process):
    deadline = time.time() + 10
    line = ""
    while time.time() < deadline:
        line = process.stdout.readline()
        if line.startswith("Serving "):
            marker = "http://127.0.0.1:"
            start = line.index(marker) + len(marker)
            port = int(line[start:].split("/", 1)[0])
            token = line.split("#zhapp_token=", 1)[1].split("&", 1)[0].strip()
            return port, token
        if process.poll() is not None:
            raise AssertionError("portable server exited: %s" % process.returncode)
    raise AssertionError("portable server did not become ready: %r" % line)


def main():
    with tempfile.TemporaryDirectory(prefix="zhapp-portable-") as workdir:
        archive = os.path.join(workdir, "demo.zhapp")
        ready = os.path.join(workdir, "ready.txt")
        storage = os.path.join(workdir, "demo.storage")
        with zipfile.ZipFile(archive, "w") as stream:
            stream.writestr("site/index.html", b"portable demo")
            stream.writestr("site/style.css", b"body { color: red; }")
            stream.writestr("site/docs/guide.txt", b"guide")

        process = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "zhapp.py"), archive,
              "--no-browser", "--port", "0", "--root", workdir,
              "--idle-timeout", "60", "--ready-file", ready],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True)
        try:
            port, token = wait_for_server(process)
            auth = {"Authorization": "Bearer " + token}

            deadline = time.time() + 5
            while not os.path.exists(ready) and time.time() < deadline:
                time.sleep(0.01)
            check(os.path.exists(ready), "ready file was not created")
            check(open(ready, "r", encoding="utf-8").read().startswith(
                "http://127.0.0.1:%d/#zhapp_token=%s&zhapp_idle_timeout=60" % (port, token)),
                "ready file did not contain the launch URL")

            status, headers, body = request(port, "GET", "/__zhapp/runtime.js")
            check(status == 200 and b"zhappRuntime" in body and
                  headers.get("Cache-Control") == "no-store" and
                  headers.get("X-Content-Type-Options") == "nosniff",
                  "built-in runtime was not served with native headers")
            check(request(port, "HEAD", "/__zhapp/runtime.js")[0] == 405,
                  "runtime.js unexpectedly allowed HEAD")

            status, headers, body = request(
                port, "GET", "/__zhapp/restart-command", headers=auth)
            check(status == 200 and token not in body.decode("utf-8") and
                  headers.get("Cache-Control") == "no-store" and
                  workdir in body.decode("utf-8") and
                  body.rstrip().endswith(b"--resume-token"),
                  "restart command was not authenticated or token-safe")
            check(request(port, "GET", "/__zhapp/restart-command")[0] == 401,
                  "restart command accepted a missing token")

            check(request(port, "GET", "/__zhapp/storage", headers=auth)[0] == 404,
                  "missing storage did not return 404")
            storage_payload = b'{"portable":true}\n'
            status, unused_headers, unused_body = request(
                port, "PUT", "/__zhapp/storage", storage_payload, auth)
            check(status == 200 and open(storage, "rb").read() == storage_payload,
                  "storage replacement failed")
            status, unused_headers, body = request(
                port, "GET", "/__zhapp/storage", headers=auth)
            check(status == 200 and body == storage_payload,
                  "storage read-back failed")

            clip_payload = "portable clipboard caf\u00e9 \U0001f600".encode("utf-8")
            check(request(port, "GET", "/__zhapp/clipboard/v1/text")[0] == 401,
                  "clipboard GET without a token was not rejected")
            check(request(port, "GET", "/__zhapp/clipboard/v1/text",
                          headers=auth)[0] == 404,
                  "empty clipboard did not return 404")
            clip_headers = dict(auth, **{"Content-Type": "text/plain; charset=utf-8"})
            status, unused_headers, body = request(
                port, "PUT", "/__zhapp/clipboard/v1/text", clip_payload, clip_headers)
            check(status == 200 and json.loads(body)["bytesWritten"] == len(clip_payload),
                  "clipboard PUT failed")
            status, unused_headers, body = request(
                port, "GET", "/__zhapp/clipboard/v1/text", headers=auth)
            check(status == 200 and body == clip_payload,
                  "clipboard read-back failed")
            check(request(port, "POST", "/__zhapp/clipboard/v1/text",
                          body=b"x", headers=auth)[0] == 405,
                  "clipboard accepted an unsupported method")

            for method, route, picker_body, content_type in (
                    ("POST", "/__zhapp/fs/v1/open", b"{}", "application/json"),
                    ("POST", "/__zhapp/fs/v1/folder", b"{}", "application/json"),
                    ("PUT", "/__zhapp/fs/v1/save", b"x", "application/octet-stream")):
                status, unused_headers, unused_body = request(
                    port, method, route, picker_body,
                    dict(auth, **{"Content-Type": content_type}))
                check(status == 501, "unconfigured picker did not return 501: %s" % route)

            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/open",
                json.dumps({"filter": "odd"}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 400 and json.loads(body)["error"]["code"] == "invalid_request",
                  "bad open filter was not rejected before the picker check")
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/folder",
                json.dumps({"directory": 7}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 400, "bad folder hint was not rejected")
            bad_filter = base64.urlsafe_b64encode(b"odd").rstrip(b"=").decode("ascii")
            status, unused_headers, body = request(
                port, "PUT", "/__zhapp/fs/v1/save", b"x",
                dict(auth, **{"Content-Type": "application/octet-stream",
                              "X-Zhapp-Dialog-Filter": bad_filter}))
            check(status == 400 and json.loads(body)["error"]["code"] == "invalid_dialog_hint",
                  "bad save hint was not rejected")

            status, unused_headers, body = request(port, "GET", "/")
            check(status == 200 and body == b"portable demo",
                  "ZIP root was not served")
            status, unused_headers, body = request(port, "GET", "/style.css")
            check(status == 200 and b"red" in body,
                  "ZIP member was not served")
            status, unused_headers, unused_body = request(
                port, "GET", "/../outside.txt")
            check(status == 403, "ZIP traversal was not rejected")

            status, headers, body = request(port, "GET", "/docs")
            check(status == 301 and body == b"" and headers.get("Location") == "/docs/",
                  "ZIP directory without a trailing slash did not redirect")
            status, unused_headers, body = request(port, "GET", "/docs/")
            check(status == 200 and b"guide.txt" in body,
                  "redirected ZIP directory was not listed")

            status, unused_headers, body = request(
                port, "GET", "/__zhapp/ping")
            check(status == 200 and body == b"", "ping failed")

            window = "/__zhapp/window?id=zhapp-abcdefghij1234"
            check(request(port, "GET", window)[0] == 401,
                  "window accepted a missing token")
            status, headers, body = request(port, "GET", window, headers=auth)
            check(status == 200 and
                  json.loads(body) == {"matched": False, "reason": "disabled"} and
                  headers.get("Cache-Control") == "no-store",
                  "window did not report disabled")
            check(request(port, "POST", window, body=b"", headers=auth)[0] == 405,
                  "window accepted a wrong method")
            check(request(port, "GET", "/__zhapp/window?id=short",
                          headers=auth)[0] == 400,
                  "window accepted a bad marker")

            target = os.path.join(workdir, "written.txt")
            encoded = base64.urlsafe_b64encode(target.encode()).rstrip(b"=")
            write_headers = dict(auth, **{
                "Content-Type": "application/octet-stream",
                "X-Zhapp-Path": encoded.decode("ascii"),
                "X-Zhapp-Write-Mode": "replace",
            })
            status, unused_headers, body = request(
                port, "PUT", "/__zhapp/fs/v1/write", b"hello\n", write_headers)
            check(status == 200 and json.loads(body)["bytesWritten"] == 6,
                  "authenticated write failed")

            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                json.dumps({"path": target}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 200 and body == b"hello\n" and
                  headers.get("X-Zhapp-Size") == "6",
                  "authenticated read failed")

            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                json.dumps({"path": target, "offset": 7}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 416, "read past EOF did not return 416")

            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                json.dumps({"directory": workdir, "glob": "*.txt"}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            records = [json.loads(line) for line in body.splitlines()]
            check(status == 200 and records[-1]["type"] == "end" and
                  any(record.get("name") == "written.txt" for record in records[:-1]),
                  "authenticated listing failed")
            written = next(record for record in records[:-1]
                           if record.get("name") == "written.txt")
            check(set(("ctime", "atime", "attributes", "readonly", "hidden",
                       "system", "reparse")) <= set(written) and
                  isinstance(written["ctime"], int) and
                  isinstance(written["attributes"], int) and
                  written["reparse"] is False,
                  "listing missed its enriched file facts")
            for bad_glob in ("x" * 1025, "sub\\*.txt"):
                status, unused_headers, unused_body = request(
                    port, "POST", "/__zhapp/fs/v1/list",
                    json.dumps({"directory": workdir, "glob": bad_glob}).encode(),
                    dict(auth, **{"Content-Type": "application/json"}))
                check(status == 400, "bad glob was not rejected: %r" % (bad_glob,))

            child = os.path.join(workdir, "child")
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/mkdir",
                json.dumps({"path": child}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 200 and os.path.isdir(child), "mkdir failed")

            nested = os.path.join(child, "nested")
            os.mkdir(nested)
            with open(os.path.join(nested, "child.txt"), "wb") as stream:
                stream.write(b"nested\n")
            copied_dir = os.path.join(workdir, "copied-directory")
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/copy",
                json.dumps({"source": child, "destination": copied_dir}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            copy_records = [json.loads(line) for line in body.splitlines() if line.strip()]
            check(status == 200 and copy_records[-1]["type"] == "end" and
                  copy_records[-1]["entries"] == 3 and
                  copy_records[-1]["skipped"] == 0 and
                  copy_records[-1]["bytes"] == 7 and
                  "content-length" not in {key.lower() for key in headers} and
                  open(os.path.join(copied_dir, "nested", "child.txt"), "rb").read() == b"nested\n",
                  "streaming directory copy failed: %r" % (copy_records[-1:],))

            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                json.dumps({"directory": workdir, "recursive": True}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            recursive_records = [json.loads(line) for line in body.splitlines()]
            check(status == 200 and any(record.get("name") == "child.txt"
                                        for record in recursive_records),
                  "recursive listing did not use the native default glob")

            json_headers = dict(auth, **{"Content-Type": "application/json"})
            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/stats",
                json.dumps({"paths": [target, child,
                                      os.path.join(workdir, "missing.txt"),
                                      "relative/path"]}).encode(),
                json_headers)
            check(status == 200, "stats status was %s" % status)
            stats_records = [json.loads(line) for line in body.splitlines()]
            check(stats_records[-1] == {"type": "end", "count": 4},
                  "stats omitted/miscounted its end record")
            file_stat, dir_stat, missing_stat, relative_stat = stats_records[:4]
            check(file_stat["name"] == "written.txt" and file_stat["kind"] == "file" and
                  file_stat["size"] == 6 and dir_stat["kind"] == "directory" and
                  dir_stat["size"] == 0,
                  "stats misreported known paths: %r" % (stats_records[:2],))
            check(set(("ctime", "atime", "attributes", "readonly", "hidden",
                       "system", "reparse", "owner", "ownerName", "access",
                       "locked", "mtimeUtc", "mtime")) <= set(file_stat) and
                  file_stat["access"] == {"read": True, "write": True,
                                          "delete": True} and
                  file_stat["locked"] is False,
                  "stats missed its owner/access enrichment")
            check(missing_stat["error"]["code"] == "not_found" and
                  missing_stat["error"]["status"] == 404,
                  "stats failed the batch instead of reporting per-entry")
            check(relative_stat["error"]["code"] == "invalid_path" and
                  "status" not in relative_stat["error"],
                  "stats misreported a non-absolute path")
            for bad in ({}, {"paths": []}, {"paths": [7]}):
                status, unused_headers, unused_body = request(
                    port, "POST", "/__zhapp/fs/v1/stats",
                    json.dumps(bad).encode(), json_headers)
                check(status == 400, "bad stats body was not rejected: %r" % (bad,))
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/stats",
                json.dumps({"paths": [target] * 1025}).encode(), json_headers)
            check(status == 413, "oversize stats batch was not rejected")
            outside_stat = os.path.join(os.path.dirname(workdir), "outside.txt")
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/stats",
                json.dumps({"paths": [target, outside_stat]}).encode(), json_headers)
            check(status == 403, "stats did not abort on an outside path")
            check(request(port, "GET", "/__zhapp/fs/v1/stats", headers=auth)[0] == 405,
                  "stats accepted a wrong method")

            list_headers = dict(auth, **{"Content-Type": "application/json"})

            def parse_ndjson(payload):
                return [json.loads(line) for line in payload.splitlines()
                        if line.strip()]

            # A large listing streams every match with no Content-Length.
            big = os.path.join(workdir, "streaming-big")
            os.mkdir(big)
            expected = ["stream-%04d.txt" % number for number in range(4500)]
            for name in expected:
                open(os.path.join(big, name), "wb").close()
            status, headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                json.dumps({"directory": big, "glob": "*"}).encode(),
                list_headers)
            check(status == 200, "large streaming list status was %s" % status)
            check("Content-Length" not in headers and
                  "content-length" not in {key.lower() for key in headers},
                  "streaming list must not send Content-Length")
            records = parse_ndjson(body)
            check(records and records[-1].get("type") == "end" and
                  records[-1].get("count") == 4500,
                  "streaming list omitted/miscounted its end record")
            check(sorted(entry["name"] for entry in records[:-1]) == expected,
                  "streaming list lost/renamed entries")

            # A missing or non-directory root keeps a real pre-stream status.
            for probe in (os.path.join(workdir, "no-such-directory"),
                          os.path.join(big, expected[0])):
                status, unused_headers, unused_body = request(
                    port, "POST", "/__zhapp/fs/v1/list",
                    json.dumps({"directory": probe}).encode(), list_headers)
                check(status == 404,
                      "non-directory list root was not rejected: %s" % probe)

            # A denied subfolder is skipped with a warning; the end count
            # excludes the warning and hidden contents never leak.  Root
            # bypasses file permissions, so the Docker lane skips this
            # fixture (the server path is still covered on Windows).
            if os.name == "posix" and os.geteuid() == 0:
                print("SKIP list warning: running as root")
            else:
                parent = os.path.join(workdir, "warn-parent")
                os.mkdir(parent)
                open(os.path.join(parent, "visible.txt"), "wb").write(b"visible")
                denied = os.path.join(parent, "denied")
                os.mkdir(denied)
                open(os.path.join(denied, "hidden.txt"), "wb").write(b"hidden")
                if os.name == "posix":
                    os.chmod(denied, 0)
                    try:
                        status, unused_headers, body = request(
                            port, "POST", "/__zhapp/fs/v1/list",
                            json.dumps({"directory": parent, "glob": "**",
                                        "recursive": True,
                                        "includeDirectories": True}).encode(),
                            list_headers)
                    finally:
                        os.chmod(denied, 0o755)
                else:
                    account = os.environ.get("USERNAME", "")
                    if os.environ.get("USERDOMAIN"):
                        account = "%s\\%s" % (os.environ["USERDOMAIN"], account)
                    check(account.strip("\\"),
                          "cannot deny access without a logon name")
                    denied_acl = subprocess.run(
                        ["icacls", denied, "/deny", account + ":(RD)"],
                        capture_output=True)
                    check(denied_acl.returncode == 0,
                          "icacls could not deny directory listing")
                    try:
                        status, unused_headers, body = request(
                            port, "POST", "/__zhapp/fs/v1/list",
                            json.dumps({"directory": parent, "glob": "**",
                                        "recursive": True,
                                        "includeDirectories": True}).encode(),
                            list_headers)
                    finally:
                        restored = subprocess.run(
                            ["icacls", denied, "/remove:d", account],
                            capture_output=True)
                        check(restored.returncode == 0,
                              "icacls could not restore directory access")
                check(status == 200, "warning list status was %s" % status)
                records = parse_ndjson(body)
                check(records and records[-1].get("type") == "end",
                      "warned walk omitted its end record")
                warnings = [entry for entry in records
                            if entry.get("type") == "warning"]
                check(len(warnings) == 1,
                      "warned walk reported %d warnings" % len(warnings))
                check(warnings[0].get("code") == "access_denied" and
                      os.path.normcase(warnings[0].get("path", "")) ==
                      os.path.normcase(denied),
                      "warning misreported the skipped folder: %r" % warnings[0])
                check(records[-1].get("count") == 2,
                      "end count must exclude warnings")
                check(not any(entry.get("name") == "hidden.txt" for entry in records),
                      "denied folder contents leaked into the listing")

            # An undecodable filename aborts the walk with a lone error
            # record and no end record.
            errdir = os.path.join(workdir, "unencodable")
            os.mkdir(errdir)
            if os.name == "posix":
                surrogate = os.path.join(os.fsencode(errdir),
                                         b"surrogate-\xff-name.txt")
                open(surrogate, "wb").close()
                try:
                    status, unused_headers, body = request(
                        port, "POST", "/__zhapp/fs/v1/list",
                        json.dumps({"directory": errdir}).encode(),
                        list_headers)
                finally:
                    os.unlink(surrogate)
            else:
                surrogate = os.path.join(errdir, "surrogate-\ud800-name.txt")
                kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
                kernel32.CreateFileW.restype = ctypes.c_void_p
                kernel32.CloseHandle.argtypes = [ctypes.c_void_p]
                created = kernel32.CreateFileW(surrogate, 0x40000000, 7, None,
                                               2, 0x80, None)
                check(created not in (0, (1 << 64) - 1),
                      "could not create the undecodable fixture")
                kernel32.CloseHandle(created)
                try:
                    status, unused_headers, body = request(
                        port, "POST", "/__zhapp/fs/v1/list",
                        json.dumps({"directory": errdir}).encode(),
                        list_headers)
                finally:
                    check(kernel32.DeleteFileW(surrogate),
                          "could not remove the undecodable fixture")
            check(status == 200, "error-record list status was %s" % status)
            records = parse_ndjson(body)
            check(len(records) == 1 and records[0].get("type") == "error" and
                  records[0].get("code") == "encoding_error",
                  "aborted walk did not end with a lone error record")

            copied = os.path.join(workdir, "copy.txt")
            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/copy",
                json.dumps({"source": target, "destination": copied}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            file_copy = [json.loads(line) for line in body.splitlines() if line.strip()]
            check(status == 200 and file_copy[-1]["type"] == "end" and
                  file_copy[-1]["entries"] == 1 and file_copy[-1]["skipped"] == 0 and
                  file_copy[-1]["bytes"] == 6 and
                  open(copied, "rb").read() == b"hello\n",
                  "streaming file copy failed: %r" % (file_copy[-1:],))

            replacement = os.path.join(workdir, "replacement.txt")
            open(replacement, "wb").write(b"old\n")
            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/copy",
                json.dumps({"source": target, "destination": replacement,
                            "overwrite": True}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            overwrite_copy = [json.loads(line) for line in body.splitlines()
                              if line.strip()]
            check(status == 200 and overwrite_copy[-1]["type"] == "end" and
                  overwrite_copy[-1]["operation"] == "copy" and
                  open(replacement, "rb").read() == b"hello\n",
                  "copy overwrite or streaming end shape failed")
            try:
                os.symlink(target, os.path.join(workdir, "copy-link.txt"))
                linkable = True
            except OSError:
                linkable = False
            if linkable:
                link_copy = os.path.join(workdir, "link-copy.txt")
                status, unused_headers, body = request(
                    port, "POST", "/__zhapp/fs/v1/copy",
                    json.dumps({"source": os.path.join(workdir, "copy-link.txt"),
                                "destination": link_copy}).encode(),
                    dict(auth, **{"Content-Type": "application/json"}))
                link_records = [json.loads(line) for line in body.splitlines()
                                if line.strip()]
                check(status == 200 and link_records[0]["type"] == "warning" and
                      link_records[0]["code"] == "reparse_point_skipped" and
                      link_records[-1]["entries"] == 0 and
                      link_records[-1]["skipped"] == 1 and
                      not os.path.exists(link_copy),
                      "reparse copy source was not skipped in-stream")

            media = os.path.join(workdir, "clip.mp3")
            open(media, "wb").write(b"0123456789abcdef")
            encoded_media = base64.urlsafe_b64encode(media.encode()).rstrip(b"=").decode("ascii")
            stream_base = "/__zhapp/fs/v1/stream?t=%s&p=%s" % (token, encoded_media)
            status, headers, body = request(port, "GET", stream_base)
            check(status == 200 and body == b"0123456789abcdef" and
                  headers.get("Content-Type") == "audio/mpeg" and
                  headers.get("Accept-Ranges") == "bytes",
                  "media stream failed")
            status, headers, body = request(
                port, "GET", stream_base, headers={"Range": "bytes=0-3"})
            check(status == 206 and body == b"0123" and
                  headers.get("Content-Range") == "bytes 0-3/16",
                  "stream range failed")
            status, unused_headers, body = request(
                port, "GET", stream_base, headers={"Range": "bytes=-4"})
            check(status == 206 and body == b"cdef", "stream suffix range failed")
            status, headers, body = request(
                port, "GET", stream_base, headers={"Range": "bytes=16-"})
            check(status == 416 and body == b"" and
                  headers.get("Content-Range") == "bytes */16",
                  "unsatisfiable stream range failed")
            status, unused_headers, body = request(
                port, "GET", stream_base, headers={"Range": "bytes=0-1,3-4"})
            check(status == 200 and body == b"0123456789abcdef",
                  "multi-range stream was not answered whole")
            status, headers, body = request(port, "HEAD", stream_base)
            check(status == 200 and body == b"" and
                  headers.get("Content-Length") == "16",
                  "stream HEAD failed")
            check(request(port, "POST", stream_base, body=b"",
                          headers={"Content-Type": "text/plain"})[0] == 405,
                  "stream accepted a wrong method")
            check(request(port, "GET", "/__zhapp/fs/v1/stream")[0] == 401,
                  "stream accepted a missing token")
            check(request(port, "GET", "/__zhapp/fs/v1/stream?t=%s&p=%s" % (
                "x" * 22, encoded_media))[0] == 401,
                  "stream accepted a wrong token")
            check(request(port, "GET", "/__zhapp/fs/v1/stream?t=%s&p=!!!" % token)[0] == 400,
                  "stream accepted a bad path")

            moved = os.path.join(workdir, "moved.txt")
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/move",
                json.dumps({"source": copied, "destination": moved}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 200 and os.path.isfile(moved) and
                  not os.path.exists(copied), "move failed")

            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                json.dumps({"path": target}).encode(),
                {"Content-Type": "application/json"})
            check(status == 401, "gateway accepted a missing token")

            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/delete",
                json.dumps({"path": target}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 404 and os.path.exists(target),
                  "portable gateway exposed deletion")

            outside = os.path.join(os.path.dirname(workdir), "outside.txt")
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/read",
                json.dumps({"path": outside}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 403, "root policy did not reject an outside path")

            check(request(port, "GET", "/__zhapp/shutdown", headers=auth)[0] == 405,
                  "shutdown accepted a wrong method")
            check(request(port, "POST", "/__zhapp/shutdown", body=b"")[0] == 401,
                  "shutdown accepted a missing token")
            status, unused_headers, body = request(
                port, "POST", "/__zhapp/shutdown", body=b"", headers=auth)
            check(status == 200 and json.loads(body) == {"shutdown": True},
                  "shutdown was not acknowledged")
            process.wait(timeout=10)
            check(process.returncode == 0, "shutdown exit was not clean")
            check(not os.path.exists(ready), "shutdown did not remove the ready file")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
            for path in (ready, storage):
                if os.path.exists(path):
                    os.unlink(path)

        # Resume tokens and deterministic picker selections make the portable
        # process usable from headless test agents without native dialogs.
        picker_open = os.path.join(workdir, "written.txt")
        picker_save = os.path.join(workdir, "picker-save.txt")
        process = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "zhapp.py"), archive,
             "--no-browser", "--port", "0", "--root", workdir,
             "--resume-token", token,
             "--picker-path", "open=" + picker_open,
             "--picker-path", "folder=" + workdir,
             "--picker-path", "save=" + picker_save],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True)
        try:
            resumed_port, resumed_token = wait_for_server(process)
            check(resumed_token == token, "resume-token was not reused")
            resumed_auth = {"Authorization": "Bearer " + resumed_token}
            status, headers, body = request(
                resumed_port, "POST", "/__zhapp/fs/v1/open", b"{}",
                dict(resumed_auth, **{"Content-Type": "application/json"}))
            check(status == 200 and body == b"hello\n",
                  "configured open picker did not read its selection")
            status, unused_headers, body = request(
                resumed_port, "POST", "/__zhapp/fs/v1/folder", b"{}",
                dict(resumed_auth, **{"Content-Type": "application/json"}))
            check(status == 200 and json.loads(body)["operation"] == "folder",
                  "configured folder picker did not return its selection")
            status, unused_headers, body = request(
                resumed_port, "PUT", "/__zhapp/fs/v1/save", b"picker\n",
                dict(resumed_auth, **{"Content-Type": "application/octet-stream"}))
            check(status == 200 and json.loads(body)["operation"] == "save" and
                  open(picker_save, "rb").read() == b"picker\n",
                  "configured save picker did not write its selection")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()

        # Application arguments ride the fragment and the restart command.
        process = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "zhapp.py"), archive,
             "--no-browser", "--port", "0", "--root", workdir,
             "--app-arg", "first & one", "--", "note.md", "--readonly"],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True)
        try:
            serving = ""
            deadline = time.time() + 10
            while time.time() < deadline:
                serving = process.stdout.readline()
                if serving.startswith("Serving "):
                    break
                if process.poll() is not None:
                    raise AssertionError("portable server exited: %s" % process.returncode)
            check("zhapp_arg=first%20%26%20one" in serving and
                  "zhapp_arg=note.md" in serving and
                  "zhapp_arg=--readonly" in serving,
                  "launch fragment missed forwarded app args: %r" % serving)
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


if __name__ == "__main__":
    main()
    print("portable server checks passed")
