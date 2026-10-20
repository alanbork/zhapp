#!/usr/bin/env python3
"""Offline smoke test for the portable Tk/HTTP implementation."""

import base64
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
            token = line.split("#zhapp_token=", 1)[1].strip()
            return port, token
        if process.poll() is not None:
            raise AssertionError("portable server exited: %s" % process.returncode)
    raise AssertionError("portable server did not become ready: %r" % line)


def main():
    with tempfile.TemporaryDirectory(prefix="zhapp-portable-") as workdir:
        archive = os.path.join(workdir, "demo.zhapp")
        with zipfile.ZipFile(archive, "w") as stream:
            stream.writestr("site/index.html", b"portable demo")
            stream.writestr("site/style.css", b"body { color: red; }")

        process = subprocess.Popen(
            [sys.executable, os.path.join(ROOT, "zhapp.py"), archive,
             "--no-browser", "--port", "0", "--root", workdir,
             "--idle-timeout", "60"],
            cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True)
        try:
            port, token = wait_for_server(process)
            auth = {"Authorization": "Bearer " + token}

            status, unused_headers, body = request(port, "GET", "/")
            check(status == 200 and body == b"portable demo",
                  "ZIP root was not served")
            status, unused_headers, body = request(port, "GET", "/style.css")
            check(status == 200 and b"red" in body,
                  "ZIP member was not served")
            status, unused_headers, unused_body = request(
                port, "GET", "/../outside.txt")
            check(status == 403, "ZIP traversal was not rejected")

            status, unused_headers, body = request(
                port, "GET", "/__zhapp/ping")
            check(status == 200 and body == b"", "ping failed")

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

            status, unused_headers, body = request(
                port, "POST", "/__zhapp/fs/v1/list",
                json.dumps({"directory": workdir, "glob": "*.txt"}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            records = [json.loads(line) for line in body.splitlines()]
            check(status == 200 and records[-1]["type"] == "end" and
                  records[0]["name"] == "written.txt",
                  "authenticated listing failed")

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
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/copy",
                json.dumps({"source": child, "destination": copied_dir}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 200 and
                  open(os.path.join(copied_dir, "nested", "child.txt"), "rb").read() == b"nested\n",
                  "directory copy failed")

            copied = os.path.join(workdir, "copy.txt")
            status, unused_headers, unused_body = request(
                port, "POST", "/__zhapp/fs/v1/copy",
                json.dumps({"source": target, "destination": copied}).encode(),
                dict(auth, **{"Content-Type": "application/json"}))
            check(status == 200 and open(copied, "rb").read() == b"hello\n",
                  "copy failed")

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
