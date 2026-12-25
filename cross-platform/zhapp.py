#!/usr/bin/env python3
"""Portable zhapp runner: static ZIP/content hosting plus a small local FS API."""

from argparse import ArgumentParser
import base64
import binascii
from contextlib import contextmanager
from datetime import datetime, timezone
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
import shlex
import stat
import sys
import tempfile
import threading
import time
from typing import Dict, Iterator, List, Optional, Sequence, Tuple
from urllib.parse import quote, unquote, urlsplit
import webbrowser
from zipfile import ZipFile

try:
    import pwd
except ImportError:  # Windows has no pwd module; stats then reports null owners.
    pwd = None  # type: ignore[assignment]


LOG = logging.getLogger("zhapp")
API_PREFIX = "/__zhapp/fs/v1/"
MAX_JSON_BYTES = 256 * 1024
MAX_READ_BYTES = 64 * 1024 * 1024
MAX_WRITE_BYTES = 64 * 1024 * 1024
MAX_STATS_PATHS = 1024
MAX_LIST_BYTES = 8 * 1024 * 1024
MAX_DIALOG_FILTER_BYTES = 16384
MAX_DIALOG_FILTER_PAIRS = 64
MAX_STORAGE_BYTES = 1024 * 1024
MAX_PATH_CHARS = 32_768
_B64_RE = re.compile(r"^[A-Za-z0-9_-]*$")
_WINDOW_MARKER_RE = re.compile(r"^[A-Za-z0-9_-]+$")
RUNTIME_PATH = Path(__file__).with_name("runtime.js")
_FILE_ATTRIBUTE_READONLY = 0x1
_FILE_ATTRIBUTE_HIDDEN = 0x2
_FILE_ATTRIBUTE_SYSTEM = 0x4
_FILE_ATTRIBUTE_DIRECTORY = 0x10
_FILE_ATTRIBUTE_ARCHIVE = 0x20
_FILE_ATTRIBUTE_REPARSE_POINT = 0x400


class ApiError(Exception):
    """An expected API failure with a stable status/code/message envelope."""

    def __init__(self, status: int, code: str, message: str, headers=None):
        super().__init__(message)
        self.status = status
        self.code = code
        self.message = message
        self.headers = headers or {}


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


def _mtime_unix_ms(path: str) -> int:
    return os.stat(path, follow_symlinks=False).st_mtime_ns // 1_000_000


def _metadata(path: str) -> Dict[str, object]:
    info = os.stat(path, follow_symlinks=False)
    kind = "directory" if stat.S_ISDIR(info.st_mode) else "file"
    return {"size": info.st_size if kind == "file" else 0,
            "mtime": info.st_mtime_ns // 1_000_000}


def _enriched_fields(name: str, info: os.stat_result) -> Dict[str, object]:
    """Native-shaped file facts: ctime/atime plus attribute flags.

    Windows reports the raw st_file_attributes DWORD. POSIX has no such
    word, so one is synthesized from mode bits (readonly), dotfile names
    (hidden), and the link bit (reparse); system is always false there.
    """
    raw = getattr(info, "st_file_attributes", None)
    if raw is not None:
        attributes = int(raw)
        readonly = bool(attributes & _FILE_ATTRIBUTE_READONLY)
        hidden = bool(attributes & _FILE_ATTRIBUTE_HIDDEN)
        system = bool(attributes & _FILE_ATTRIBUTE_SYSTEM)
        reparse = bool(attributes & _FILE_ATTRIBUTE_REPARSE_POINT)
    else:
        readonly = not (info.st_mode & 0o222)
        hidden = name.startswith(".")
        system = False
        reparse = stat.S_ISLNK(info.st_mode)
        attributes = (_FILE_ATTRIBUTE_DIRECTORY if stat.S_ISDIR(info.st_mode)
                      else _FILE_ATTRIBUTE_ARCHIVE)
        if readonly:
            attributes |= _FILE_ATTRIBUTE_READONLY
        if hidden:
            attributes |= _FILE_ATTRIBUTE_HIDDEN
        if reparse:
            attributes |= _FILE_ATTRIBUTE_REPARSE_POINT
    return {"ctime": info.st_ctime_ns // 1_000_000,
            "atime": info.st_atime_ns // 1_000_000,
            "attributes": attributes, "readonly": readonly,
            "hidden": hidden, "system": system, "reparse": reparse}


def _glob_match(pattern: str, text: str) -> bool:
    """Match the native gateway's *, ?, and ** path semantics."""
    if pattern.startswith("**/"):
        return (_glob_match(pattern[3:], text) or
                any(_glob_match(pattern[3:], text[index + 1:])
                    for index, char in enumerate(text) if char == "/"))
    if pattern.startswith("**"):
        if pattern[2:] == "":
            return True
        return (_glob_match(pattern[2:], text) or
                any(_glob_match(pattern[2:], text[index:])
                    for index in range(len(text) + 1)))
    if not pattern:
        return not text
    if pattern[0] == "*":
        return (_glob_match(pattern[1:], text) or
                (bool(text) and text[0] != "/" and _glob_match(pattern, text[1:])))
    if pattern[0] == "?":
        return bool(text) and text[0] != "/" and _glob_match(pattern[1:], text[1:])
    return bool(text) and pattern[0].lower() == text[0].lower() and _glob_match(pattern[1:], text[1:])


def _json_bytes(value: object) -> bytes:
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode("utf-8")


def _query_value(target: str, name: str, maximum: int) -> Optional[str]:
    """First query value for name, raw (never percent-decoded), or None."""
    mark = target.find("?")
    if mark < 0:
        return None
    for part in target[mark + 1:].split("&"):
        key, _, text = part.partition("=")
        if key == name:
            return text if len(text) <= maximum else None
    return None


def _stream_mime_type(path: str) -> str:
    name = path.replace("\\", "/").rsplit("/", 1)[-1]
    dot = name.rfind(".")
    if dot < 0:
        return "application/octet-stream"
    return {".mp4": "video/mp4", ".m4v": "video/x-m4v",
            ".webm": "video/webm", ".mp3": "audio/mpeg",
            ".m4a": "audio/mp4", ".wav": "audio/wav",
            ".ogg": "audio/ogg", ".flac": "audio/flac"}.get(
                name[dot:].lower(), "application/octet-stream")


def _parse_stream_range(header: str, size: int) -> Tuple[int, int, int]:
    """Port of the native single-range parser.

    Returns (result, start, end): 0 sends the whole file (200), 1 sends
    start..end (206), 2 is unsatisfiable (416). A missing, multi-range, or
    malformed Range header is 0; only a well-formed but past-EOF range is 2.
    """
    whole = (0, 0, size - 1 if size else 0)
    if not header or header[:6].lower() != "bytes=":
        return whole
    value = header[6:].lstrip(" \t")
    if "," in value:
        return whole

    def digits(text: str) -> Tuple[str, str]:
        index = 0
        while index < len(text) and "0" <= text[index] <= "9":
            index += 1
        return text[:index], text[index:]

    if value.startswith("-"):
        count_text, rest = digits(value[1:])
        if not count_text or len(count_text) > 20 or rest.strip(" \t"):
            return whole
        count = int(count_text)
        if not count or not size:
            return 2, 0, 0
        if count >= size:
            return 1, 0, size - 1
        return 1, size - count, size - 1
    first_text, rest = digits(value)
    if not first_text or len(first_text) > 20 or not rest.startswith("-"):
        return whole
    last_text, rest = digits(rest[1:])
    if len(last_text) > 20 or rest.strip(" \t"):
        return whole
    first = int(first_text)
    if not size or first >= size:
        return 2, 0, 0
    if last_text:
        last = int(last_text)
        if last < first:
            return 2, 0, 0
        return 1, first, min(last, size - 1)
    return 1, first, size - 1


def _warn_code(error: OSError) -> str:
    if getattr(error, "errno", None) in (getattr(os, "EACCES", 13), getattr(os, "EPERM", 1)):
        return "access_denied"
    return "io_error"


def _warn_message(code: str) -> str:
    if code == "access_denied":
        return "Access to the folder was denied."
    return "The folder could not be enumerated."


def _stat_error(error: OSError) -> Dict[str, object]:
    if isinstance(error, FileNotFoundError):
        return {"code": "not_found", "message": "The file was not found.",
                "status": 404}
    if isinstance(error, PermissionError):
        return {"code": "access_denied", "message": "Access to the file was denied.",
                "status": 403}
    return {"code": "io_error", "message": "The filesystem operation failed.",
            "status": 500}


def _contains_parent_symlink(value: str) -> bool:
    """Lexical symlink check over every component except the final one."""
    parent = os.path.dirname(os.path.abspath(value))
    return bool(parent) and _contains_symlink(parent)


def _copy_warn_code(error: OSError) -> Tuple[str, str]:
    if isinstance(error, FileNotFoundError):
        return "not_found", "The file was not found."
    if isinstance(error, PermissionError):
        return "access_denied", "Access to the file was denied."
    if isinstance(error, FileExistsError):
        return "destination_exists", "The destination already exists."
    return "io_error", "The filesystem operation failed."


def _valid_dialog_filter(value: str) -> bool:
    """Native dialog-filter shape: NUL-separated label/pattern pairs."""
    if not value:
        return True
    try:
        encoded = value.encode("utf-8")
    except UnicodeEncodeError:
        return False
    if len(encoded) > MAX_DIALOG_FILTER_BYTES:
        return False
    fields = value.split("\0")
    if len(fields) < 2 or len(fields) % 2 or len(fields) > MAX_DIALOG_FILTER_PAIRS * 2:
        return False
    return all(field and all(ord(char) >= 0x20 and ord(char) != 0x7f for char in field)
               for field in fields)


def _decode_dialog_hint(value: str) -> Optional[str]:
    """Base64url UTF-8 dialog hint, or None when malformed. Empty is absent."""
    if not value:
        return ""
    if not _B64_RE.match(value) or len(value) % 4 == 1:
        return None
    try:
        return base64.urlsafe_b64decode(value + "=" * (-len(value) % 4)).decode("utf-8")
    except (ValueError, UnicodeDecodeError, binascii.Error):
        return None


def _iter_list(directory: str, pattern: str, recursive: bool,
               include_dirs: bool, include_reparse: bool) -> Iterator[Tuple[str, object]]:
    """Yield ("match", record) and ("warning", (code, path)) list items."""
    if not recursive:
        try:
            with os.scandir(directory) as entries:
                for entry in entries:
                    if not include_reparse and entry.is_symlink():
                        continue
                    if entry.is_dir(follow_symlinks=False) and not include_dirs:
                        continue
                    if not _glob_match(pattern, entry.name):
                        continue
                    try:
                        info = entry.stat(follow_symlinks=False)
                    except OSError:
                        continue
                    kind = "directory" if stat.S_ISDIR(info.st_mode) else "file"
                    millis, stamp = _mtime_fields(entry.path)
                    record = {"path": os.path.abspath(entry.path),
                              "name": entry.name, "kind": kind,
                              "size": info.st_size if kind == "file" else 0,
                              "mtimeUtc": stamp, "mtime": millis}
                    record.update(_enriched_fields(entry.name, info))
                    yield "match", record
        except OSError as error:
            if isinstance(error, (BrokenPipeError, ConnectionResetError)):
                raise
            yield "warning", (_warn_code(error), directory)
        return
    errors: List[OSError] = []
    walker = os.walk(directory, topdown=True, followlinks=False,
                     onerror=errors.append)
    for current, dirs, files in walker:
        if not include_reparse:
            dirs[:] = [name for name in dirs if not os.path.islink(os.path.join(current, name))]
        names = (files + dirs) if include_dirs else files
        for name in names:
            full = os.path.join(current, name)
            if not include_reparse and os.path.islink(full):
                continue
            relative = os.path.relpath(full, directory).replace(os.sep, "/")
            if not _glob_match(pattern, relative):
                continue
            try:
                info = os.stat(full, follow_symlinks=False)
            except OSError:
                continue
            kind = "directory" if stat.S_ISDIR(info.st_mode) else "file"
            millis, stamp = _mtime_fields(full)
            record = {"path": os.path.abspath(full), "name": os.path.basename(full),
                      "kind": kind,
                      "size": info.st_size if kind == "file" else 0,
                      "mtimeUtc": stamp, "mtime": millis}
            record.update(_enriched_fields(os.path.basename(full), info))
            yield "match", record
        while errors:
            error = errors.pop(0)
            yield "warning", (_warn_code(error),
                              error.filename if getattr(error, "filename", None) else current)
    # os.walk reports a failure on its final advance after the last item.
    while errors:
        error = errors.pop(0)
        yield "warning", (_warn_code(error),
                          error.filename if getattr(error, "filename", None) else directory)


class ZhappServer(http.server.ThreadingHTTPServer):
    """Loopback server state shared by request handlers and the idle monitor."""

    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, address, handler, content, roots: Sequence[str], token: str,
                 idle_timeout: int, script_path: str, storage_path: str,
                 picker_paths: Dict[str, str], restart_command: str):
        super().__init__(address, handler)
        self.content = content
        self.roots = list(roots)
        self.token = token
        self.idle_timeout = idle_timeout
        self.last_activity = time.monotonic()
        self.activity_lock = threading.Lock()
        self.stop_event = threading.Event()
        self.script_path = script_path
        self.storage_path = storage_path
        self.picker_paths = picker_paths
        self.restart_command = restart_command
        self.clipboard_text = ""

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
        if args and "/__zhapp/fs/v1/stream?" in args[0]:
            # Never log the stream query: it carries the token and path.
            redacted = re.sub(r"/__zhapp/fs/v1/stream\?\S*",
                              "/__zhapp/fs/v1/stream", args[0])
            args = (redacted,) + args[1:]
        LOG.info("%s - %s", self.address_string(), fmt % args)

    def _headers(self, content_type: str, length: int) -> None:
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(length))
        self.send_header("Connection", "close")

    def _send_bytes(self, status: int, data: bytes, content_type: str = "application/octet-stream",
                    extra_headers=None) -> None:
        self.send_response(status)
        self._headers(content_type, len(data))
        for name, value in (extra_headers or {}).items():
            self.send_header(name, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    def _send_json(self, status: int, value: object, extra_headers=None) -> None:
        self._send_bytes(status, _json_bytes(value), "application/json; charset=utf-8", extra_headers)

    def _error(self, error: ApiError) -> None:
        self._send_json(error.status, {"error": {"code": error.code, "message": error.message}},
                        error.headers)

    def _require_auth(self) -> None:
        header = self.headers.get("Authorization", "")
        prefix = "Bearer "
        supplied = header[len(prefix):] if header[:len(prefix)].lower() == prefix.lower() else ""
        if not supplied or not hmac.compare_digest(supplied, self.server.token):
            raise ApiError(401, "unauthorized", "A valid bearer token is required.")

    def _method_not_allowed(self, allowed: str) -> None:
        raise ApiError(405, "method_not_allowed", "Use %s." % allowed)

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
                    if "?" not in self.path:
                        self.send_response(301)
                        self.send_header("Location", urlsplit(self.path).path + "/")
                        self.send_header("Content-Length", "0")
                        self.send_header("Connection", "close")
                        self.end_headers()
                        return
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
        pattern = body.get("glob", "**" if bool(body.get("recursive", False)) else "*")
        if (not isinstance(pattern, str) or not pattern or len(pattern) > 1024
                or "\x00" in pattern or "\\" in pattern):
            raise ApiError(400, "invalid_glob", "glob must be a non-empty pattern.")
        recursive = bool(body.get("recursive", False))
        include_dirs = bool(body.get("includeDirectories", body.get("include_directories", False)))
        include_reparse = bool(body.get("includeReparsePoints", body.get("include_reparse_points", False)))
        # The stream is the signaling channel: everything above keeps a real
        # HTTP status, then 200 goes out immediately with no Content-Length
        # and one line per match as found.  No caps, no sorting (a stream
        # cannot sort); only the end record means success.
        self.send_response(200)
        self.send_header("Content-Type", "application/x-ndjson; charset=utf-8")
        self.send_header("Connection", "close")
        self.end_headers()
        matches = 0
        try:
            for kind, payload in _iter_list(directory, pattern, recursive,
                                            include_dirs, include_reparse):
                if kind == "warning":
                    code, path = payload  # type: ignore[misc]
                    try:
                        self.wfile.write(_json_bytes(
                            {"type": "warning", "code": code, "path": path,
                             "message": _warn_message(code)}) + b"\n")
                    except UnicodeError:
                        self.wfile.write(_json_bytes(
                            {"type": "error", "code": "encoding_error",
                             "message": "A filename could not be encoded."}) + b"\n")
                        return
                    continue
                try:
                    line = _json_bytes(payload)
                except UnicodeError:
                    self.wfile.write(_json_bytes(
                        {"type": "error", "code": "encoding_error",
                         "message": "A filename could not be encoded."}) + b"\n")
                    return
                self.wfile.write(line + b"\n")
                matches += 1
        except (BrokenPipeError, ConnectionResetError):
            return
        try:
            self.wfile.write(_json_bytes({"type": "end", "count": matches}) + b"\n")
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _stats(self, body: Dict[str, object]) -> None:
        paths = body.get("paths")
        if (not isinstance(paths, list) or not paths
                or any(not isinstance(item, str) for item in paths)):
            raise ApiError(400, "invalid_request", "A non-empty paths array is required.")
        if len(paths) > MAX_STATS_PATHS:
            raise ApiError(413, "stats_limit", "Too many paths were requested.")
        # Stats stays buffered, like the native route: per-entry errors never
        # fail the batch, but an outside-roots path aborts it whole.
        lines: List[bytes] = []
        total = 0

        def emit(record: Dict[str, object]) -> None:
            nonlocal total
            try:
                line = _json_bytes(record) + b"\n"
            except UnicodeError:
                raise ApiError(500, "encoding_error",
                               "A stats record could not be encoded.")
            if total + len(line) > MAX_LIST_BYTES:
                raise ApiError(413, "list_limit", "The stats result is too large.")
            lines.append(line)
            total += len(line)

        for raw in paths:
            try:
                canonical = _canonical_path(raw)
            except ApiError:
                emit({"path": raw,
                      "error": {"code": "invalid_path",
                                "message": "The path is not an absolute path."}})
                continue
            if not any(_common_path(canonical, root) for root in self.server.roots):
                raise ApiError(403, "outside_authorized_roots",
                               "Path is outside the authorized roots.")
            # The lstat stays lexical so a link reports itself, never its
            # target; the roots check above already vetted the resolved path.
            try:
                info = os.lstat(os.path.abspath(raw))
            except OSError as error:
                emit({"path": raw, "error": _stat_error(error)})
                continue
            tail = max(raw.rfind("/"), raw.rfind("\\"))
            name = raw if tail < 0 else raw[tail + 1:]
            kind = "directory" if stat.S_ISDIR(info.st_mode) else "file"
            millis, stamp = _mtime_fields(os.path.abspath(raw))
            record = {"path": raw, "name": name, "kind": kind,
                      "size": 0 if kind == "directory" else info.st_size,
                      "mtimeUtc": stamp, "mtime": millis}
            record.update(_enriched_fields(name, info))
            owner: Optional[str] = None
            owner_name: Optional[str] = None
            if pwd is not None:
                owner = str(info.st_uid)
                try:
                    owner_name = pwd.getpwuid(info.st_uid).pw_name
                except KeyError:
                    owner_name = None
            parent = os.path.dirname(canonical) or canonical
            record["owner"] = owner
            record["ownerName"] = owner_name
            record["access"] = {"read": os.access(canonical, os.R_OK),
                                "write": os.access(canonical, os.W_OK),
                                "delete": os.access(parent, os.W_OK)}
            record["locked"] = False
            emit(record)
        end = _json_bytes({"type": "end", "count": len(paths)}) + b"\n"
        if total + len(end) > MAX_LIST_BYTES:
            raise ApiError(413, "list_limit", "The stats result is too large.")
        lines.append(end)
        data = b"".join(lines)
        self.send_response(200)
        self._headers("application/x-ndjson; charset=utf-8", len(data))
        self.end_headers()
        self.wfile.write(data)

    def _read(self, body: Dict[str, object], picker_authorized: bool = False) -> None:
        path = (_canonical_path(body.get("path")) if picker_authorized else
                self._path(body.get("path"), reject_symlinks=True))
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
            if offset > size:
                raise ApiError(416, "invalid_offset", "The offset is past the end of the file.")
            amount = min(size - offset, MAX_READ_BYTES) if length is None else min(length, size - offset)
            if length is None and size - offset > MAX_READ_BYTES:
                raise ApiError(413, "read_too_large", "Requested read exceeds the configured limit.")
            with open(path, "rb") as source:
                source.seek(offset)
                data = source.read(amount)
            millis = _mtime_unix_ms(path)
        except ApiError:
            raise
        except OSError:
            raise ApiError(403, "access_denied", "File could not be read.")
        self.send_response(200)
        self._headers("application/octet-stream", len(data))
        self.send_header("X-Zhapp-Path", _b64url_encode(path))
        self.send_header("X-Zhapp-Size", str(size))
        self.send_header("X-Zhapp-Mtime", str(millis))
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
        # Mtime precondition, replace only: the client's snapshot must not be
        # older than the file.  Matches the Windows gateway, including 404 for
        # a vanished file and the fresh X-Zhapp-Mtime header on 412.
        snapshot = self.headers.get("X-Zhapp-Mtime", "")
        if mode == "replace" and snapshot:
            if not snapshot.isdigit():
                raise ApiError(400, "invalid_mtime", "X-Zhapp-Mtime must be a decimal millisecond value.")
            try:
                current_ms = _mtime_unix_ms(path)
            except OSError:
                raise ApiError(404, "not_found", "The file was not found.")
            if current_ms > int(snapshot):
                raise ApiError(412, "mtime_mismatch",
                               "The file was modified after the client's snapshot.",
                               headers={"X-Zhapp-Mtime": str(current_ms)})
        data = self._body(MAX_WRITE_BYTES)
        parent = os.path.dirname(path)
        if not os.path.isdir(parent):
            raise ApiError(404, "not_found", "Write parent directory was not found.")
        self._write_path(path, data, mode)
        metadata = _metadata(path)
        self._send_json(200, {"bytesWritten": len(data), "size": metadata["size"],
                              "mtime": metadata["mtime"]})

    def _write_path(self, path: str, data: bytes, mode: str = "replace") -> None:
        parent = os.path.dirname(path)
        try:
            if mode == "append":
                with open(path, "ab") as target:
                    target.write(data)
                    target.flush()
                    os.fsync(target.fileno())
                return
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
        except OSError as error:
            if getattr(error, "errno", None) == getattr(os, "EXDEV", 18):
                raise ApiError(409, "cross_volume", "The operation crossed filesystem volumes.")
            raise ApiError(403, "access_denied", "File could not be written.")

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
        self._send_json(200, {"operation": "mkdir", "path": body.get("path")})

    def _move(self, body: Dict[str, object]) -> None:
        source, destination = self._path_pair(body)
        if not os.path.lexists(source) or os.path.islink(source):
            raise ApiError(404, "not_found", "Source was not found.")
        if _common_path(destination, source):
            raise ApiError(400, "invalid_destination", "Destination cannot be inside the source.")
        overwrite = bool(body.get("overwrite", False))
        if os.path.lexists(destination):
            if os.path.isdir(source) != os.path.isdir(destination):
                raise ApiError(409, "destination_type", "The source and destination must both be files or both be directories.")
            if not overwrite:
                raise ApiError(409, "destination_exists", "The destination already exists; set overwrite to true.")
        if not os.path.isdir(os.path.dirname(destination)):
            raise ApiError(404, "not_found", "Destination parent was not found.")
        try:
            if overwrite:
                os.replace(source, destination)
            else:
                os.rename(source, destination)
        except OSError as error:
            if getattr(error, "errno", None) == getattr(os, "EXDEV", 18):
                raise ApiError(409, "cross_volume", "Move does not support cross-volume paths.")
            raise ApiError(403, "access_denied", "Source could not be moved.")
        self._send_json(200, {"operation": "move", "source": body.get("source"),
                              "destination": body.get("destination"),
                              "metadata": _metadata(destination)})

    def _copy(self, body: Dict[str, object]) -> None:
        raw_source = body.get("source")
        raw_destination = body.get("destination")
        if isinstance(raw_source, str) and _contains_parent_symlink(raw_source):
            raise ApiError(403, "reparse_point", "Path contains a symbolic link.")
        if isinstance(raw_destination, str) and _contains_parent_symlink(raw_destination):
            raise ApiError(403, "reparse_point", "Path contains a symbolic link.")
        source = self._path(raw_source)
        destination = self._path(raw_destination)
        # Link checks stay lexical: canonicalization already resolved the
        # final component, and ancestors above are link-free by now.
        lexical_source = os.path.abspath(raw_source)
        lexical_destination = os.path.abspath(raw_destination)
        if not os.path.lexists(lexical_source):
            raise ApiError(404, "not_found", "Source was not found.")
        if _common_path(destination, source):
            raise ApiError(400, "invalid_destination", "Destination cannot be inside the source.")
        overwrite = bool(body.get("overwrite", False))
        if os.path.lexists(lexical_destination):
            if os.path.islink(lexical_destination):
                raise ApiError(403, "reparse_point", "Path contains a symbolic link.")
            if os.path.isdir(source) != os.path.isdir(destination):
                raise ApiError(409, "destination_type", "The source and destination must both be files or both be directories.")
            if not overwrite:
                raise ApiError(409, "destination_exists", "The destination already exists; set overwrite to true.")
        if not os.path.isdir(os.path.dirname(destination)):
            raise ApiError(404, "not_found", "Destination parent was not found.")
        source_is_link = os.path.islink(lexical_source)
        source_is_dir = os.path.isdir(source)
        if source_is_dir and not os.path.lexists(destination):
            # The destination root is setup, not tree work: without it no
            # entry could proceed, so it is created before the stream starts.
            try:
                os.mkdir(destination)
            except OSError:
                raise ApiError(403, "access_denied", "Source could not be copied.")
        # The stream is the signaling channel, like list: 200 on acceptance,
        # periodic progress, one warning per skipped entry, and exactly one
        # terminal record. entries counts every file and directory copied
        # INCLUDING the root; skipped counts every entry not copied, exactly
        # one warning each; bytes counts file content bytes actually copied.
        self.send_response(200)
        self.send_header("Content-Type", "application/x-ndjson; charset=utf-8")
        self.send_header("Connection", "close")
        self.end_headers()
        entries = 0
        skipped = 0
        copied_bytes = 0
        last_progress = time.monotonic()

        def warn(code: str, path: str, message: str) -> bool:
            nonlocal skipped
            try:
                line = _json_bytes({"type": "warning", "code": code, "path": path,
                                    "message": message}) + b"\n"
            except UnicodeError:
                try:
                    self.wfile.write(_json_bytes(
                        {"type": "error", "code": "encoding_error",
                         "message": "Could not encode a path."}) + b"\n")
                except (BrokenPipeError, ConnectionResetError):
                    pass
                return False
            skipped += 1
            try:
                self.wfile.write(line)
            except (BrokenPipeError, ConnectionResetError):
                return False
            return True

        def poll() -> bool:
            nonlocal last_progress
            now = time.monotonic()
            if now - last_progress < 0.25:
                return True
            last_progress = now
            try:
                self.wfile.write(_json_bytes(
                    {"type": "progress", "entries": entries,
                     "bytes": copied_bytes}) + b"\n")
            except (BrokenPipeError, ConnectionResetError):
                return False
            return True

        def fatal() -> None:
            try:
                self.wfile.write(_json_bytes(
                    {"type": "error", "code": "io_error",
                     "message": "The volume is no longer available."}) + b"\n")
            except (BrokenPipeError, ConnectionResetError):
                pass

        alive = True
        if source_is_link:
            alive = warn("reparse_point_skipped", lexical_source,
                         "Reparse points are not copied.")
        elif not source_is_dir:
            try:
                shutil.copyfile(source, destination)
            except OSError as error:
                code, message = _copy_warn_code(error)
                alive = warn(code, source, message)
            else:
                entries = 1
                try:
                    copied_bytes = os.path.getsize(destination)
                except OSError:
                    copied_bytes = 0
        else:
            # Iterative pre-order copy over an explicit stack: no depth or
            # entry cap remains, and reparse points are never followed.
            entries = 1
            pending = [(source, destination)]
            while pending and alive:
                current_src, current_dst = pending.pop()
                if not poll():
                    alive = False
                    break
                try:
                    with os.scandir(current_src) as scanner:
                        children = list(scanner)
                except OSError as error:
                    if not os.path.lexists(destination):
                        fatal()
                        alive = False
                        break
                    code, message = _copy_warn_code(error)
                    alive = warn(code, current_src, message)
                    continue
                for child in children:
                    if not alive:
                        break
                    if not poll():
                        alive = False
                        break
                    child_src = child.path
                    child_dst = os.path.join(current_dst, child.name)
                    if child.is_symlink():
                        alive = warn("reparse_point_skipped", child_src,
                                     "Reparse points are not copied.")
                        continue
                    try:
                        child_stat = child.stat(follow_symlinks=False)
                    except OSError as error:
                        code, message = _copy_warn_code(error)
                        alive = warn(code, child_src, message)
                        continue
                    child_is_dir = stat.S_ISDIR(child_stat.st_mode)
                    child_is_file = stat.S_ISREG(child_stat.st_mode)
                    if os.path.lexists(child_dst):
                        if os.path.islink(child_dst):
                            alive = warn("reparse_point_skipped", child_src,
                                         "The destination is a reparse point and was not replaced.")
                            continue
                        if child_is_dir != os.path.isdir(child_dst):
                            alive = warn("destination_exists", child_src,
                                         "The source and destination must both be files or both be directories.")
                            continue
                        if not overwrite:
                            alive = warn("destination_exists", child_src,
                                         "The destination already exists.")
                            continue
                    if child_is_dir:
                        if not os.path.lexists(child_dst):
                            try:
                                os.mkdir(child_dst)
                            except OSError as error:
                                if not os.path.lexists(destination):
                                    fatal()
                                    alive = False
                                    break
                                code, message = _copy_warn_code(error)
                                alive = warn(code, child_src, message)
                                continue
                        pending.append((child_src, child_dst))
                        entries += 1
                    elif child_is_file:
                        try:
                            shutil.copyfile(child_src, child_dst)
                        except OSError as error:
                            if not os.path.lexists(destination):
                                fatal()
                                alive = False
                                break
                            code, message = _copy_warn_code(error)
                            alive = warn(code, child_src, message)
                            continue
                        entries += 1
                        copied_bytes += child_stat.st_size
                    else:
                        alive = warn("io_error", child_src,
                                     "The file could not be copied.")
        if alive:
            try:
                self.wfile.write(_json_bytes(
                    {"type": "end", "operation": "copy", "source": raw_source,
                     "destination": raw_destination, "entries": entries,
                     "skipped": skipped, "bytes": copied_bytes}) + b"\n")
            except (BrokenPipeError, ConnectionResetError):
                pass

    def _send_runtime(self) -> None:
        if self.command != "GET":
            self._method_not_allowed("GET only")
        try:
            data = RUNTIME_PATH.read_bytes()
        except OSError:
            raise ApiError(500, "internal_error", "The built-in runtime is unavailable.")
        self.send_response(200)
        self._headers("application/javascript; charset=utf-8", len(data))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Pragma", "no-cache")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.end_headers()
        self.wfile.write(data)

    def _storage(self) -> None:
        self._require_auth()
        path = self.server.storage_path
        if self.command == "GET":
            if not os.path.isfile(path):
                raise ApiError(404, "storage_unavailable", "This application has no storage file.")
            try:
                if os.path.getsize(path) > MAX_STORAGE_BYTES:
                    raise ApiError(413, "storage_limit", "The storage file exceeds the 1 MB limit.")
                data = Path(path).read_bytes()
                self.send_response(200)
                self._headers("application/octet-stream", len(data))
                self.send_header("X-Zhapp-Path", _b64url_encode(path))
                self.send_header("X-Zhapp-Size", str(len(data)))
                self.send_header("X-Zhapp-Mtime", str(_mtime_unix_ms(path)))
                self.end_headers()
                self.wfile.write(data)
            except ApiError:
                raise
            except OSError:
                raise ApiError(403, "access_denied", "Storage could not be read.")
            return
        if self.command != "PUT":
            self._method_not_allowed("GET or PUT for storage")
        data = self._body(MAX_STORAGE_BYTES)
        if not os.path.isdir(os.path.dirname(path)):
            raise ApiError(404, "not_found", "Storage parent directory was not found.")
        self._write_path(path, data, "replace")
        metadata = _metadata(path)
        self._send_json(200, {"bytesWritten": len(data), "size": metadata["size"],
                              "mtime": metadata["mtime"]})

    def _picker_path(self, kind: str) -> str:
        path = self.server.picker_paths.get(kind, "")
        if not path:
            raise ApiError(501, "dialog_unavailable", "Native dialogs are not available.")
        return _canonical_path(path)

    def _open_picker(self) -> None:
        body = self._json_body()
        dialog_filter = body.get("filter", "")
        if (not isinstance(body.get("directory", ""), str)
                or not isinstance(body.get("name", ""), str)
                or not isinstance(dialog_filter, str)
                or not _valid_dialog_filter(dialog_filter)):
            raise ApiError(400, "invalid_request",
                           "A JSON dialog request with a valid filter is required.")
        path = self._picker_path("open")
        if not os.path.isfile(path) or os.path.islink(path):
            raise ApiError(409, "selected_not_file", "The selected path is not a regular file.")
        self._read({"path": path}, picker_authorized=True)

    def _folder_picker(self) -> None:
        body = self._json_body()
        if not isinstance(body.get("directory", ""), str):
            raise ApiError(400, "invalid_request",
                           "A JSON dialog request is required.")
        path = self._picker_path("folder")
        if not os.path.isdir(path) or os.path.islink(path):
            raise ApiError(409, "selected_not_directory", "The selected path is not a directory.")
        self._send_json(200, {"operation": "folder", "path": path})

    def _save_picker(self) -> None:
        if self.headers.get("Transfer-Encoding", "").lower().startswith("chunked"):
            raise ApiError(400, "chunked_unsupported", "Chunked requests are not supported.")
        raw_length = self.headers.get("Content-Length")
        if raw_length is not None:
            try:
                over_limit = int(raw_length) > MAX_WRITE_BYTES
            except ValueError:
                over_limit = False
            if over_limit:
                raise ApiError(413, "request_too_large",
                               "Request body exceeds the configured limit.")
        directory_hint = _decode_dialog_hint(
            self.headers.get("X-Zhapp-Dialog-Directory", ""))
        name_hint = _decode_dialog_hint(self.headers.get("X-Zhapp-Dialog-Name", ""))
        filter_hint = _decode_dialog_hint(
            self.headers.get("X-Zhapp-Dialog-Filter", ""))
        if (directory_hint is None or name_hint is None or filter_hint is None
                or not _valid_dialog_filter(filter_hint)):
            raise ApiError(400, "invalid_dialog_hint",
                           "Native dialog hints must be base64url-encoded UTF-8 with a valid filter.")
        data = self._body(MAX_WRITE_BYTES)
        path = self._picker_path("save")
        if os.path.lexists(path) and (os.path.islink(path) or os.path.isdir(path)):
            raise ApiError(409, "invalid_destination", "Save destination is not a regular file.")
        if not os.path.isdir(os.path.dirname(path)):
            raise ApiError(404, "not_found", "Save parent directory was not found.")
        self._write_path(path, data, "replace")
        metadata = _metadata(path)
        self._send_json(200, {"operation": "save", "path": path,
                              "bytesWritten": len(data), "size": metadata["size"],
                              "mtime": metadata["mtime"]})

    def _clipboard_text(self) -> None:
        """Host-side clipboard parity for the portable lane.

        The portable lane has no OS clipboard; it keeps one process-wide
        UTF-8 text slot so the demo's clipboard controls exercise the same
        contract (bearer-only, empty -> 404 clipboard_empty, 64 MiB cap).
        """
        self._require_auth()
        if self.command == "GET":
            text = getattr(self.server, "clipboard_text", "")
            if not text:
                raise ApiError(404, "clipboard_empty", "The clipboard does not contain text.")
            data = text.encode("utf-8")
            if len(data) > MAX_WRITE_BYTES:
                raise ApiError(413, "body_limit", "The clipboard text is too large.")
            self.send_response(200)
            self._headers("text/plain; charset=utf-8", len(data))
            self.end_headers()
            self.wfile.write(data)
            return
        if self.command != "PUT":
            self._method_not_allowed("GET or PUT for clipboard text")
        if self.headers.get("Transfer-Encoding", "").lower().startswith("chunked"):
            raise ApiError(400, "chunked_unsupported", "Chunked requests are not supported.")
        data = self._body(MAX_WRITE_BYTES)
        try:
            text = data.decode("utf-8")
        except UnicodeDecodeError:
            raise ApiError(400, "invalid_utf8", "The clipboard text is not valid UTF-8.")
        self.server.clipboard_text = text
        self._send_json(200, {"bytesWritten": len(data)})

    def _window(self) -> None:
        # The portable lane never arms a window watch, so every valid call
        # honestly reports disabled; the marker rules still match native.
        self._require_auth()
        if self.command != "GET":
            self._method_not_allowed("GET only")
        marker = _query_value(self.path, "id", 128)
        if (not marker or len(marker) < 16 or len(marker) > 64
                or not marker.startswith("zhapp-")
                or not _WINDOW_MARKER_RE.match(marker)):
            raise ApiError(400, "invalid_request", "A valid window id is required.")
        self._send_json(200, {"matched": False, "reason": "disabled"},
                        {"Cache-Control": "no-store"})

    def _shutdown(self) -> None:
        self._require_auth()
        if self.command != "POST":
            self._method_not_allowed("POST only")
        self._send_json(200, {"shutdown": True}, {"Cache-Control": "no-store"})
        self.wfile.flush()
        self.server.stop_event.set()
        threading.Thread(target=self.server.shutdown, daemon=True).start()

    def _stream(self) -> None:
        # The single deliberate exception to bearer-only auth: media
        # elements cannot send an Authorization header, so this read-only
        # route takes the token from the query instead. Every other route
        # keeps requiring the bearer header.
        if self.command not in ("GET", "HEAD"):
            raise ApiError(405, "method_not_allowed",
                           "Use GET or HEAD for media streams.")
        token = _query_value(self.path, "t", 128)
        if not token or not hmac.compare_digest(token, self.server.token):
            raise ApiError(401, "unauthorized", "A valid stream token is required.")
        try:
            raw = _b64url_decode(_query_value(self.path, "p", 2048) or "", "p")
            path = _canonical_path(raw)
        except ApiError:
            raise ApiError(400, "invalid_request",
                           "A valid absolute path is required.")
        if not any(_common_path(path, root) for root in self.server.roots):
            raise ApiError(403, "outside_authorized_roots",
                           "Path is outside the authorized roots.")
        if os.path.isdir(path):
            raise ApiError(400, "not_a_file", "The path is a directory.")
        try:
            size = os.path.getsize(path)
        except OSError as error:
            if isinstance(error, FileNotFoundError):
                raise ApiError(404, "not_found", "The file was not found.")
            if isinstance(error, PermissionError):
                raise ApiError(403, "access_denied", "Access to the file was denied.")
            raise ApiError(500, "io_error", "Could not read file metadata.")
        result, start, end = _parse_stream_range(
            self.headers.get("Range", ""), size)
        if result == 2:
            self.send_response(416)
            self.send_header("Content-Range", "bytes */%d" % size)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return
        if result == 1:
            count = end - start + 1
            self.send_response(206)
            self.send_header("Content-Type", _stream_mime_type(raw))
            self.send_header("Content-Length", str(count))
            self.send_header("Content-Range", "bytes %d-%d/%d" % (start, end, size))
        else:
            start = 0
            count = size
            self.send_response(200)
            self.send_header("Content-Type", _stream_mime_type(raw))
            self.send_header("Content-Length", str(size))
        self.send_header("Accept-Ranges", "bytes")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command == "HEAD":
            return
        try:
            with open(path, "rb") as source:
                source.seek(start)
                remaining = count
                while remaining:
                    chunk = source.read(min(65536, remaining))
                    if not chunk:
                        break
                    remaining -= len(chunk)
                    self.wfile.write(chunk)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _gateway(self, route: str) -> None:
        self._require_auth()
        if self.command == "POST" and route == "list":
            self._list(self._json_body())
        elif self.command == "POST" and route == "stats":
            self._stats(self._json_body())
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
        elif route == "open":
            if self.command != "POST": self._method_not_allowed("POST for native dialog requests")
            self._open_picker()
        elif route == "folder":
            if self.command != "POST": self._method_not_allowed("POST for native dialog requests")
            self._folder_picker()
        elif route == "save":
            if self.command != "PUT": self._method_not_allowed("PUT for native file saves")
            self._save_picker()
        elif route in ("list", "stats", "read", "mkdir", "move", "copy", "recycle", "write"):
            raise ApiError(405, "method_not_allowed", "The HTTP method is not allowed for this route.")
        else:
            raise ApiError(404, "not_found", "Filesystem route was not found.")

    def do_HEAD(self):
        self.do_GET()

    def do_GET(self):
        self.server.touch()
        try:
            route = urlsplit(self.path).path
            if route == "/__zhapp/runtime.js":
                self._send_runtime()
            elif route == "/__zhapp/restart-command":
                if self.command != "GET":
                    self._method_not_allowed("GET only")
                self._require_auth()
                self.send_response(200)
                self._headers("text/plain; charset=utf-8", len(self.server.restart_command.encode("utf-8")))
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                self.wfile.write(self.server.restart_command.encode("utf-8"))
            elif route == "/__zhapp/ping":
                if self.command != "GET":
                    self._method_not_allowed("GET only")
                self._send_bytes(200, b"", "text/plain; charset=utf-8")
            elif route == "/__zhapp/window":
                self._window()
            elif route == "/__zhapp/shutdown":
                self._shutdown()
            elif route == "/__zhapp/storage":
                self._storage()
            elif route == "/__zhapp/clipboard/v1/text":
                self._clipboard_text()
            elif route == "/__zhapp/fs/v1/stream":
                self._stream()
            elif route.startswith(API_PREFIX):
                self._gateway(route[len(API_PREFIX):])
            elif self.server.content[0] == "zip":
                if self.command not in ("GET", "HEAD"):
                    self._method_not_allowed("GET and HEAD only")
                self._serve_zip()
            else:
                if self.command not in ("GET", "HEAD"):
                    self._method_not_allowed("GET and HEAD only")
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


def _storage_path(content_path: Path) -> str:
    if content_path.suffix:
        return str(content_path.with_suffix(".storage"))
    return str(Path(str(content_path) + ".storage"))


def _valid_resume_token(value: str) -> bool:
    if not isinstance(value, str) or len(value) != 22 or not _B64_RE.match(value):
        return False
    try:
        decoded = base64.urlsafe_b64decode(value + "=" * (-len(value) % 4))
    except (ValueError, binascii.Error):
        return False
    canonical = base64.urlsafe_b64encode(decoded).rstrip(b"=").decode("ascii")
    return len(decoded) == 16 and canonical == value


def _picker_options(values: Sequence[str], parser) -> Dict[str, str]:
    result = {}
    for value in values:
        if "=" not in value:
            parser.error("--picker-path must use KIND=PATH")
        kind, path = value.split("=", 1)
        if kind not in ("open", "folder", "save") or not path:
            parser.error("--picker-path kind must be open, folder, or save")
        result[kind] = str(Path(path).expanduser().resolve())
    return result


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
    parser.add_argument("app_args", nargs="*", metavar="APP_ARG",
                        help="Application argument forwarded via the launch fragment")
    parser.add_argument("-p", "--port", type=int, default=0, help="Port (default: ephemeral)")
    parser.add_argument("-B", "--no-browser", action="store_true", help="Do not open a browser")
    parser.add_argument("--root", action="append", type=Path, help="Authorized filesystem root; may be repeated")
    parser.add_argument("--idle-timeout", type=int, default=60 * 60, help="Stop after this many idle seconds (0 disables)")
    parser.add_argument("--ready-file", type=Path, help="Write the launch URL when the listener is ready")
    parser.add_argument("--resume-token", help="Reuse a previously issued 128-bit capability token")
    parser.add_argument("--picker-path", action="append", default=[], metavar="KIND=PATH",
                        help="Deterministic picker selection for open, folder, or save")
    parser.add_argument("--app-arg", action="append", default=[], metavar="VALUE",
                        help="Application argument forwarded via the launch fragment")
    parser.add_argument("-v", "--verbose", action="count", default=0, help="Verbose logging")
    args = parser.parse_args(argv)
    if args.port < 0 or args.port > 65535 or args.idle_timeout < 0:
        parser.error("port must be 0..65535 and idle-timeout must be non-negative")
    if args.resume_token and not _valid_resume_token(args.resume_token):
        parser.error("resume-token must be an unpadded base64url encoding of 16 bytes")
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
    token = args.resume_token or base64.urlsafe_b64encode(os.urandom(16)).rstrip(b"=").decode("ascii")
    picker_paths = _picker_options(args.picker_path, parser)
    handler = make_handler(content, roots, token)
    server = ZhappServer(("127.0.0.1", args.port), handler, content, roots, token,
                         args.idle_timeout, str(Path(__file__).resolve()),
                         _storage_path(content_path), picker_paths, "")
    host, port = server.server_address
    forwarded = list(args.app_arg) + list(args.app_args)
    url = "http://%s:%d/#zhapp_token=%s&zhapp_idle_timeout=%d" % (
        host, port, token, args.idle_timeout)
    for value in forwarded:
        url += "&zhapp_arg=" + quote(value, safe="")
    command = [sys.executable, str(Path(__file__).resolve()), str(content_path),
               "--no-browser", "--port", str(port), "--idle-timeout", str(args.idle_timeout)]
    for root in roots:
        command += ["--root", root]
    for value in forwarded:
        command += ["--app-arg", value]
    command += ["--resume-token"]
    server.restart_command = " ".join(shlex.quote(item) for item in command)
    print("Serving %s at %s" % (content_path.name, url), flush=True)
    if content[2]:
        print("  (root inside archive: %s)" % content[2], flush=True)
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    monitor = threading.Thread(target=_idle_monitor, args=(server,), daemon=True)
    monitor.start()
    ready_path = args.ready_file.expanduser().resolve() if args.ready_file else None
    if ready_path:
        try:
            ready_path.write_text(url, encoding="utf-8")
        except OSError as error:
            print("Warning: could not write ready file: %s" % error, file=sys.stderr, flush=True)
    if not args.no_browser:
        webbrowser.open(url)
    try:
        _control_window(server, content_path.name, url, ", ".join(roots))
    finally:
        server.stop_event.set()
        if thread.is_alive():
            server.shutdown()
        server.server_close()
        if ready_path:
            try:
                ready_path.unlink()
            except FileNotFoundError:
                pass
    print("Stopped.", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
