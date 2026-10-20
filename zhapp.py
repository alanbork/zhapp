#!/usr/bin/env python3
"""Portable zhapp runner: static ZIP/content hosting plus a small local FS API."""

from argparse import ArgumentParser
import base64
from contextlib import contextmanager
from datetime import datetime, timezone
import fnmatch
import hmac
import http.server
import json
import logging
import mimetypes
import os
from pathlib import Path
import posixpath
import re
import shutil
import stat
import sys
import tempfile
import threading
import time
from typing import Dict, Iterator, List, Optional, Sequence, Tuple
from urllib.parse import unquote, urlsplit
import webbrowser
from zipfile import ZipFile


LOG = logging.getLogger("zhapp")
API_PREFIX = "/__zhapp/fs/v1/"
MAX_JSON_BYTES = 256 * 1024
MAX_READ_BYTES = 16 * 1024 * 1024
MAX_WRITE_BYTES = 16 * 1024 * 1024
MAX_LIST_BYTES = 2 * 1024 * 1024
MAX_LIST_ENTRIES = 10_000
MAX_COPY_ENTRIES = 10_000
MAX_COPY_DEPTH = 64
MAX_COPY_BYTES = 64 * 1024 * 1024
MAX_PATH_CHARS = 32_768
_B64_RE = re.compile(r"^[A-Za-z0-9_-]*$")


class ApiError(Exception):
    """An expected API failure with a stable status/code/message envelope."""

    def __init__(self, status: int, code: str, message: str):
        super().__init__(message)
        self.status = status
        self.code = code
        self.message = message


def find_index_root(zf: ZipFile) -> str:
    """Return the shallowest ZIP directory containing index.html or index.htm."""
    candidates = []
    for name in zf.namelist():
        lower = name.lower()
        if lower.endswith("index.html") or lower.endswith("index.htm"):
            candidates.append((name.count("/"), name))
    if not candidates:
        return ""
    best = sorted(candidates)[0][1]
    return best.rsplit("/", 1)[0] + "/" if "/" in best else ""


def _b64url_encode(value: str) -> str:
    return base64.urlsafe_b64encode(value.encode("utf-8")).rstrip(b"=").decode("ascii")


def _b64url_decode(value: str, field: str) -> str:
    if not isinstance(value, str) or not _B64_RE.match(value) or len(value) % 4 == 1:
        raise ApiError(400, "invalid_path", "%s must be base64url UTF-8." % field)
    try:
        raw = base64.urlsafe_b64decode(value + "=" * (-len(value) % 4))
        return raw.decode("utf-8")
    except (ValueError, UnicodeDecodeError):
        raise ApiError(400, "invalid_path", "%s must be base64url UTF-8." % field)


def _reject_controls(value: str) -> None:
    if not value or len(value) > MAX_PATH_CHARS or "\x00" in value:
        raise ApiError(400, "invalid_path", "Path must be a non-empty absolute UTF-8 path.")
    if any(ord(char) < 32 or ord(char) == 127 for char in value):
        raise ApiError(400, "invalid_path", "Path contains a control character.")


def _canonical_path(value: object) -> str:
    if not isinstance(value, str):
        raise ApiError(400, "invalid_path", "Path must be a string.")
    _reject_controls(value)
    if not os.path.isabs(value):
        raise ApiError(400, "invalid_path", "Path must be absolute.")
    return os.path.realpath(os.path.abspath(value))


def _contains_symlink(value: str) -> bool:
    """Check lexical path components before realpath would hide a link."""
    absolute = os.path.abspath(value)
    drive, tail = os.path.splitdrive(absolute)
    current = drive + os.sep
    for component in tail.strip(os.sep).split(os.sep):
        if not component:
            continue
        current = os.path.join(current, component)
        if os.path.islink(current):
            return True
    return False


def _common_path(left: str, right: str) -> bool:
    try:
        return os.path.normcase(os.path.commonpath([left, right])) == os.path.normcase(right)
    except ValueError:
        return False


def _mtime_fields(path: str) -> Tuple[int, str]:
    mtime_ns = os.stat(path, follow_symlinks=False).st_mtime_ns
    millis = mtime_ns // 1_000_000
    stamp = datetime.fromtimestamp(mtime_ns / 1_000_000_000, timezone.utc)
    return millis, stamp.isoformat(timespec="milliseconds").replace("+00:00", "Z")


def _json_bytes(value: object) -> bytes:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


class ZhappServer(http.server.ThreadingHTTPServer):
    """Loopback server state shared by request handlers and the idle monitor."""

    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, handler, content, roots: Sequence[str], token: str, idle_timeout: int):
        super().__init__(address, handler)
        self.content = content
        self.roots = list(roots)
        self.token = token
        self.idle_timeout = idle_timeout
        self.last_activity = time.monotonic()
        self.activity_lock = threading.Lock()
        self.stop_event = threading.Event()

    def touch(self) -> None:
        with self.activity_lock:
            self.last_activity = time.monotonic()

    def is_idle(self) -> bool:
        if not self.idle_timeout:
            return False
        with self.activity_lock:
            return time.monotonic() - self.last_activity >= self.idle_timeout


class ZipHandler(http.server.BaseHTTPRequestHandler):
    """Static handler and authenticated filesystem gateway for one process."""

    server: ZhappServer
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        LOG.info("%s - %s", self.address_string(), fmt % args)

    def _headers(self, content_type: str, length: int) -> None:
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(length))
        self.send_header("Connection", "close")

    def _send_bytes(self, status: int, data: bytes, content_type: str = "application/octet-stream") -> None:
        self.send_response(status)
        self._headers(content_type, len(data))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def _send_json(self, status: int, value: object) -> None:
        self._send_bytes(status, _json_bytes(value), "application/json; charset=utf-8")

    def _error(self, error: ApiError) -> None:
        self._send_json(error.status, {"error": {"code": error.code, "message": error.message}})

    def _require_auth(self) -> None:
        header = self.headers.get("Authorization", "")
        prefix = "Bearer "
        supplied = header[len(prefix):] if header.startswith(prefix) else ""
        if not supplied or not hmac.compare_digest(supplied, self.server.token):
            raise ApiError(401, "unauthorized", "A valid bearer token is required.")

    def _body(self, maximum: int) -> bytes:
        raw_length = self.headers.get("Content-Length")
        if raw_length is None:
            raise ApiError(400, "missing_content_length", "Content-Length is required.")
        try:
            length = int(raw_length)
        except ValueError:
            raise ApiError(400, "invalid_content_length", "Content-Length must be an integer.")
        if length < 0:
            raise ApiError(400, "invalid_content_length", "Content-Length must be non-negative.")
        if length > maximum:
            raise ApiError(413, "request_too_large", "Request body exceeds the configured limit.")
        body = self.rfile.read(length)
        if len(body) != length:
            raise ApiError(400, "truncated_request", "Request body was truncated.")
        return body

    def _json_body(self) -> Dict[str, object]:
        try:
            value = json.loads(self._body(MAX_JSON_BYTES).decode("utf-8"))
        except UnicodeDecodeError:
            raise ApiError(400, "invalid_json", "Request JSON must be UTF-8.")
        except json.JSONDecodeError:
            raise ApiError(400, "invalid_json", "Request body must be valid JSON.")
        if not isinstance(value, dict):
            raise ApiError(400, "invalid_json", "Request JSON must be an object.")
        return value

    def _path(self, value: object, reject_symlinks: bool = False) -> str:
        if reject_symlinks and isinstance(value, str) and _contains_symlink(value):
            raise ApiError(403, "reparse_point", "Path contains a symbolic link.")
        path = _canonical_path(value)
        if not any(_common_path(path, root) for root in self.server.roots):
            raise ApiError(403, "outside_authorized_roots", "Path is outside the authorized roots.")
        return path

    def _path_pair(self, body: Dict[str, object]) -> Tuple[str, str]:
        source = self._path(body.get("source"), reject_symlinks=True)
        destination = self._path(body.get("destination"), reject_symlinks=True)
        return source, destination

    @contextmanager
    def zip_file(self) -> Iterator[ZipFile]:
        with ZipFile(self.server.content[1], "r") as zf:
            yield zf

    def _static_path(self) -> Tuple[str, Optional[Path]]:
        raw = unquote(urlsplit(self.path).path)
        if raw.startswith("/__zhapp/"):
            return raw, None
        if self.server.content[0] == "zip":
            return raw, None
        if self.server.content[0] == "file":
            return raw, Path(self.server.content[1]) if raw in ("", "/") else None
        relative = posixpath.normpath(raw.lstrip("/"))
        if relative in ("", "."):
            relative = "index.html"
        if relative == ".." or relative.startswith("../"):
            return raw, None
        candidate = (Path(self.server.content[1]) / relative).resolve()
        root = Path(self.server.content[1]).resolve()
        return raw, candidate if _common_path(str(candidate), str(root)) else None

    def _serve_zip(self) -> None:
        with self.zip_file() as zf:
            raw = unquote(urlsplit(self.path).path).lstrip("/")
            if any(component == ".." for component in raw.split("/")):
                raise ApiError(403, "path_traversal", "Archive paths may not traverse outside the content root.")
            prefix = self.server.content[2]
            full = prefix + raw
            if not raw or raw.endswith("/"):
                for index_name in ("index.html", "index.htm"):
                    candidate = full.rstrip("/") + "/" + index_name if full else prefix + index_name
                    if candidate in zf.namelist():
                        full = candidate
                        break
            if full.endswith("/") or full not in zf.namelist():
                if full and not full.endswith("/") and any(name.startswith(full + "/") for name in zf.namelist()):
                    full += "/"
                if not full.endswith("/"):
                    self._send_bytes(404, b"Not found\n", "text/plain; charset=utf-8")
                    return
                rows = []
                seen = set()
                for info in zf.infolist():
                    if not info.filename.startswith(full):
                        continue
                    rest = info.filename[len(full):]
                    if not rest:
                        continue
                    entry = rest.split("/", 1)[0] + ("/" if "/" in rest or info.is_dir() else "")
                    if entry in seen:
                        continue
                    seen.add(entry)
                    rows.append("<li><a href=%r>%s</a></li>" % (entry, entry))
                html = ("<!doctype html><title>Directory listing</title><h1>Directory listing</h1>"
                        "<ul>%s</ul>" % "".join(sorted(rows))).encode("utf-8")
                self._send_bytes(200, html, "text/html; charset=utf-8")
                return
            info = zf.getinfo(full)
            self.send_response(200)
            self._headers(mimetypes.guess_type(full)[0] or "application/octet-stream", info.file_size)
            self.end_headers()
            if self.command != "HEAD":
                with zf.open(info, "r") as source:
                    shutil.copyfileobj(source, self.wfile)

    def _serve_file_or_directory(self) -> None:
        _, candidate = self._static_path()
        if candidate is None or not candidate.exists():
            self._send_bytes(404, b"Not found\n", "text/plain; charset=utf-8")
            return
        if candidate.is_dir():
            index = next((candidate / name for name in ("index.html", "index.htm")
                          if (candidate / name).is_file()), None)
            if index:
                candidate = index
            else:
                items = []
                for item in sorted(candidate.iterdir(), key=lambda p: p.name.lower()):
                    suffix = "/" if item.is_dir() else ""
                    items.append("<li><a href=%r>%s%s</a></li>" % (item.name + suffix, item.name, suffix))
                self._send_bytes(200, ("<!doctype html><ul>%s</ul>" % "".join(items)).encode("utf-8"),
                                 "text/html; charset=utf-8")
                return
        try:
            size = candidate.stat().st_size
            self.send_response(200)
            self._headers(mimetypes.guess_type(str(candidate))[0] or "application/octet-stream", size)
            self.end_headers()
            if self.command != "HEAD":
                with candidate.open("rb") as source:
                    shutil.copyfileobj(source, self.wfile)
        except OSError:
            self._send_bytes(404, b"Not found\n", "text/plain; charset=utf-8")

    def _list(self, body: Dict[str, object]) -> None:
        directory = self._path(body.get("directory", body.get("path")), reject_symlinks=True)
        if not os.path.isdir(directory):
            raise ApiError(404, "not_found", "Directory was not found.")
        pattern = body.get("glob", "*")
        if not isinstance(pattern, str) or not pattern or len(pattern) > 512 or "\x00" in pattern:
            raise ApiError(400, "invalid_glob", "glob must be a non-empty pattern.")
        recursive = bool(body.get("recursive", False))
        include_dirs = bool(body.get("includeDirectories", body.get("include_directories", False)))
        include_reparse = bool(body.get("includeReparsePoints", body.get("include_reparse_points", False)))
        candidates = []
        if recursive:
            walker = os.walk(directory, topdown=True, followlinks=False)
            for current, dirs, files in walker:
                if not include_reparse:
                    dirs[:] = [name for name in dirs if not os.path.islink(os.path.join(current, name))]
                names = (files + dirs) if include_dirs else files
                for name in names:
                    full = os.path.join(current, name)
                    if not include_reparse and os.path.islink(full):
                        continue
                    relative = os.path.relpath(full, directory).replace(os.sep, "/")
                    if fnmatch.fnmatchcase(relative.lower(), pattern.lower()) or (
                            ("/" not in pattern and fnmatch.fnmatchcase(os.path.basename(relative).lower(), pattern.lower())) or
                            pattern.lower().startswith("**/") and
                            fnmatch.fnmatchcase(relative.lower(), pattern[3:].lower())):
                        candidates.append(full)
        else:
            with os.scandir(directory) as entries:
                for entry in entries:
                    if not include_reparse and entry.is_symlink():
                        continue
                    if entry.is_dir(follow_symlinks=False) and not include_dirs:
                        continue
                    if fnmatch.fnmatchcase(entry.name.lower(), pattern.lower()):
                        candidates.append(entry.path)
        if len(candidates) > MAX_LIST_ENTRIES:
            raise ApiError(413, "list_too_large", "Directory listing exceeds the configured limit.")
        lines = []
        response_bytes = 0
        for full in sorted(candidates, key=lambda item: os.path.relpath(item, directory).lower()):
            try:
                info = os.stat(full, follow_symlinks=False)
            except OSError:
                continue
            kind = "directory" if stat.S_ISDIR(info.st_mode) else "file"
            millis, stamp = _mtime_fields(full)
            record = {"path": os.path.abspath(full), "name": os.path.basename(full), "kind": kind,
                      "size": info.st_size if kind == "file" else 0,
                      "mtimeUtc": stamp, "mtimeUnixMs": millis}
            line = _json_bytes(record)
            lines.append(line)
            response_bytes += len(line) + 1
            if response_bytes > MAX_LIST_BYTES:
                raise ApiError(413, "list_too_large", "Directory listing exceeds the configured limit.")
        end_line = _json_bytes({"type": "end", "count": len(lines)})
        if response_bytes + len(end_line) + 1 > MAX_LIST_BYTES:
            raise ApiError(413, "list_too_large", "Directory listing exceeds the configured limit.")
        lines.append(end_line)
        self._send_bytes(200, b"\n".join(lines) + b"\n", "application/x-ndjson; charset=utf-8")

    def _read(self, body: Dict[str, object]) -> None:
        path = self._path(body.get("path"), reject_symlinks=True)
        if os.path.islink(path) or not os.path.isfile(path):
            raise ApiError(404, "not_found", "File was not found.")
        offset = body.get("offset", 0)
        length = body.get("length")
        if not isinstance(offset, int) or isinstance(offset, bool) or offset < 0:
            raise ApiError(400, "invalid_offset", "offset must be a non-negative integer.")
        if length is not None and (not isinstance(length, int) or isinstance(length, bool) or length < 0):
            raise ApiError(400, "invalid_length", "length must be a non-negative integer.")
        if length is not None and length > MAX_READ_BYTES:
            raise ApiError(413, "read_too_large", "Requested read exceeds the configured limit.")
        try:
            size = os.path.getsize(path)
            amount = min(size - offset if offset < size else 0, MAX_READ_BYTES) if length is None else min(length, max(0, size - offset))
            if length is None and size - offset > MAX_READ_BYTES:
                raise ApiError(413, "read_too_large", "Requested read exceeds the configured limit.")
            with open(path, "rb") as source:
                source.seek(offset)
                data = source.read(amount)
            millis = int(os.path.getmtime(path) * 1_000_000)
        except ApiError:
            raise
        except OSError:
            raise ApiError(403, "access_denied", "File could not be read.")
        self.send_response(200)
        self._headers("application/octet-stream", len(data))
        self.send_header("X-Zhapp-Path", _b64url_encode(path))
        self.send_header("X-Zhapp-Size", str(size))
        self.send_header("X-Zhapp-Mtime-Us", str(millis))
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def _write(self) -> None:
        path = self._path(_b64url_decode(self.headers.get("X-Zhapp-Path", ""), "X-Zhapp-Path"),
                          reject_symlinks=True)
        if os.path.lexists(path) and (os.path.islink(path) or os.path.isdir(path)):
            raise ApiError(409, "invalid_destination", "Write destination is not a regular file.")
        mode = self.headers.get("X-Zhapp-Write-Mode", "replace").lower()
        if mode not in ("replace", "append"):
            raise ApiError(400, "invalid_write_mode", "Write mode must be replace or append.")
        data = self._body(MAX_WRITE_BYTES)
        parent = os.path.dirname(path)
        if not os.path.isdir(parent):
            raise ApiError(404, "not_found", "Write parent directory was not found.")
        try:
            if mode == "append":
                with open(path, "ab") as target:
                    target.write(data)
                    target.flush()
                    os.fsync(target.fileno())
            else:
                fd, temporary = tempfile.mkstemp(prefix=".zhapp-", dir=parent)
                try:
                    with os.fdopen(fd, "wb") as target:
                        target.write(data)
                        target.flush()
                        os.fsync(target.fileno())
                    os.replace(temporary, path)
                finally:
                    if os.path.exists(temporary):
                        os.unlink(temporary)
            size = os.path.getsize(path)
            millis = int(os.path.getmtime(path) * 1_000_000)
        except OSError:
            raise ApiError(403, "access_denied", "File could not be written.")
        self._send_json(200, {"path": path, "bytesWritten": len(data), "size": size,
                              "mtimeUnixMs": millis // 1000})

    def _mkdir(self, body: Dict[str, object]) -> None:
        path = self._path(body.get("path"), reject_symlinks=True)
        if os.path.lexists(path):
            raise ApiError(409, "already_exists", "Directory already exists.")
        parent = os.path.dirname(path)
        if not os.path.isdir(parent):
            raise ApiError(404, "not_found", "Parent directory was not found.")
        try:
            os.mkdir(path)
        except OSError:
            raise ApiError(403, "access_denied", "Directory could not be created.")
        self._send_json(200, {"path": path, "created": True})

    def _move(self, body: Dict[str, object]) -> None:
        source, destination = self._path_pair(body)
        if not os.path.lexists(source) or os.path.islink(source):
            raise ApiError(404, "not_found", "Source was not found.")
        if _common_path(destination, source):
            raise ApiError(400, "invalid_destination", "Destination cannot be inside the source.")
        if os.path.lexists(destination) and not bool(body.get("overwrite", False)):
            raise ApiError(409, "already_exists", "Destination already exists.")
        if not os.path.isdir(os.path.dirname(destination)):
            raise ApiError(404, "not_found", "Destination parent was not found.")
        try:
            os.replace(source, destination) if bool(body.get("overwrite", False)) else os.rename(source, destination)
        except OSError:
            raise ApiError(403, "access_denied", "Source could not be moved.")
        self._send_json(200, {"source": source, "destination": destination, "moved": True})

    def _copy_tree(self, source: str, destination: str, depth: int, state: List[int]) -> None:
        if depth > MAX_COPY_DEPTH:
            raise ApiError(413, "copy_too_large", "Directory copy exceeds the configured depth.")
        os.mkdir(destination)
        with os.scandir(source) as entries:
            for entry in entries:
                if entry.is_symlink():
                    continue
                target = os.path.join(destination, entry.name)
                if entry.is_dir(follow_symlinks=False):
                    state[0] += 1
                    if state[0] > MAX_COPY_ENTRIES:
                        raise ApiError(413, "copy_too_large", "Directory copy exceeds the configured entry limit.")
                    self._copy_tree(entry.path, target, depth + 1, state)
                elif entry.is_file(follow_symlinks=False):
                    size = entry.stat(follow_symlinks=False).st_size
                    state[0] += 1
                    state[1] += size
                    if state[0] > MAX_COPY_ENTRIES or state[1] > MAX_COPY_BYTES:
                        raise ApiError(413, "copy_too_large", "Directory copy exceeds the configured size limit.")
                    shutil.copyfile(entry.path, target)

    def _copy(self, body: Dict[str, object]) -> None:
        source, destination = self._path_pair(body)
        if not os.path.lexists(source) or os.path.islink(source):
            raise ApiError(404, "not_found", "Source was not found.")
        if _common_path(destination, source):
            raise ApiError(400, "invalid_destination", "Destination cannot be inside the source.")
        if os.path.lexists(destination):
            raise ApiError(409, "already_exists", "Destination already exists.")
        if not os.path.isdir(os.path.dirname(destination)):
            raise ApiError(404, "not_found", "Destination parent was not found.")
        try:
            if os.path.isdir(source):
                self._copy_tree(source, destination, 0, [0, 0])
            else:
                if os.path.getsize(source) > MAX_COPY_BYTES:
                    raise ApiError(413, "copy_too_large", "File copy exceeds the configured size limit.")
                shutil.copyfile(source, destination)
        except ApiError:
            raise
        except OSError:
            raise ApiError(403, "access_denied", "Source could not be copied.")
        self._send_json(200, {"source": source, "destination": destination, "copied": True})

    def _gateway(self, route: str) -> None:
        self._require_auth()
        if self.command == "POST" and route == "list":
            self._list(self._json_body())
        elif self.command == "POST" and route == "read":
            self._read(self._json_body())
        elif self.command == "PUT" and route == "write":
            self._write()
        elif self.command == "POST" and route == "mkdir":
            self._mkdir(self._json_body())
        elif self.command == "POST" and route == "move":
            self._move(self._json_body())
        elif self.command == "POST" and route == "copy":
            self._copy(self._json_body())
        else:
            raise ApiError(404, "not_found", "Filesystem route was not found.")

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        self.server.touch()
        try:
            route = urlsplit(self.path).path
            if route == "/__zhapp/ping":
                self._send_bytes(200, b"", "text/plain; charset=utf-8")
            elif route.startswith(API_PREFIX):
                self._gateway(route[len(API_PREFIX):])
            elif self.server.content[0] == "zip":
                self._serve_zip()
            else:
                self._serve_file_or_directory()
        except ApiError as error:
            self._error(error)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception:
            LOG.exception("request failed")
            self._error(ApiError(500, "internal_error", "The request could not be completed."))

    def do_POST(self):
        self.do_GET()

    def do_PUT(self):
        self.do_GET()


def make_handler(content, roots: Sequence[str], token: str):
    class Handler(ZipHandler):
        pass

    return Handler


def _content_spec(path: Path) -> Tuple[str, str, str]:
    resolved = str(path.resolve())
    if path.is_dir():
        return "directory", resolved, ""
    if path.is_file() and path.suffix.lower() not in (".zip", ".zhapp"):
        return "file", resolved, ""
    with ZipFile(resolved, "r") as archive:
        prefix = find_index_root(archive)
    return "zip", resolved, prefix


def _idle_monitor(server: ZhappServer) -> None:
    while not server.stop_event.wait(0.25):
        if server.is_idle():
            LOG.info("idle timeout reached")
            server.stop_event.set()
            server.shutdown()
            return


def _control_window(server: ZhappServer, title: str, url: str, root_label: str) -> None:
    """Keep the legacy Tk control window, with a headless console fallback."""
    try:
        import tkinter as tk
        from tkinter import ttk
        window = tk.Tk()
    except Exception:
        try:
            while not server.stop_event.wait(0.25):
                pass
        except KeyboardInterrupt:
            server.stop_event.set()
        return
    window.title("zhapp")
    window.resizable(False, False)
    frame = ttk.Frame(window, padding=12)
    frame.grid()
    ttk.Label(frame, text="Serving:").grid(column=0, row=0, sticky="w")
    ttk.Label(frame, text=title, font=("", 10, "bold")).grid(column=1, row=0, sticky="w")
    ttk.Label(frame, text="URL:").grid(column=0, row=1, sticky="w")
    url_label = ttk.Label(frame, text=url, foreground="blue", cursor="hand2")
    url_label.grid(column=1, row=1, sticky="w")
    url_label.bind("<Button-1>", lambda _event: webbrowser.open(url))
    ttk.Label(frame, text="Authorized root: %s" % root_label).grid(column=0, row=2, columnspan=2, sticky="w")

    def stop():
        server.stop_event.set()
        server.shutdown()
        window.destroy()

    ttk.Button(frame, text="Stop server", command=stop).grid(column=0, row=3, columnspan=2, pady=(12, 0))
    window.protocol("WM_DELETE_WINDOW", stop)

    def poll():
        if server.stop_event.is_set():
            window.destroy()
        else:
            window.after(200, poll)

    window.after(200, poll)
    window.mainloop()


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = ArgumentParser(description="Serve a ZIP or static content with a local authenticated filesystem gateway.")
    parser.add_argument("content", type=Path, help="ZIP/archive, directory, or single static file")
    parser.add_argument("-p", "--port", type=int, default=0, help="Port (default: ephemeral)")
    parser.add_argument("-B", "--no-browser", action="store_true", help="Do not open a browser")
    parser.add_argument("--root", action="append", type=Path, help="Authorized filesystem root; may be repeated")
    parser.add_argument("--idle-timeout", type=int, default=0, help="Stop after this many idle seconds (0 disables)")
    parser.add_argument("-v", "--verbose", action="count", default=0, help="Verbose logging")
    args = parser.parse_args(argv)
    if args.port < 0 or args.port > 65535 or args.idle_timeout < 0:
        parser.error("port must be 0..65535 and idle-timeout must be non-negative")
    level = {0: logging.WARNING, 1: logging.INFO, 2: logging.DEBUG}.get(args.verbose, logging.DEBUG)
    logging.basicConfig(level=level, format="%(asctime)s %(levelname)-8s %(message)s", datefmt="%H:%M:%S")
    content_path = args.content.expanduser().resolve()
    if not content_path.exists():
        print("Error: %s not found" % content_path, file=sys.stderr)
        return 1
    try:
        content = _content_spec(content_path)
    except Exception as error:
        # Keep malformed archives as a concise CLI error without a traceback.
        print("Error: cannot open content: %s" % error, file=sys.stderr)
        return 1
    default_root = str(content_path if content[0] == "directory" else content_path.parent)
    roots = [str(path.expanduser().resolve()) for path in (args.root or [Path(default_root)])]
    for root in roots:
        if not os.path.isdir(root):
            print("Error: authorized root is not a directory: %s" % root, file=sys.stderr)
            return 1
    token = base64.urlsafe_b64encode(os.urandom(32)).rstrip(b"=").decode("ascii")
    handler = make_handler(content, roots, token)
    server = ZhappServer(("127.0.0.1", args.port), handler, content, roots, token, args.idle_timeout)
    host, port = server.server_address
    url = "http://%s:%d/#zhapp_token=%s" % (host, port, token)
    print("Serving %s at %s" % (content_path.name, url), flush=True)
    if content[2]:
        print("  (root inside archive: %s)" % content[2], flush=True)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    monitor = threading.Thread(target=_idle_monitor, args=(server,), daemon=True)
    monitor.start()
    if not args.no_browser:
        webbrowser.open(url)
    try:
        _control_window(server, content_path.name, url, ", ".join(roots))
    finally:
        server.stop_event.set()
        if thread.is_alive():
            server.shutdown()
        server.server_close()
    print("Stopped.", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
