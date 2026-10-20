#define _WIN32_WINNT 0x0601

#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zip_archive.h"
#include "fs_gateway.h"
#include "compat_stl.h"
#include "resource.h"

#pragma comment(lib, "ws2_32.lib")

static const UINT WM_ZHAPP_TRAY = WM_APP + 1;
static const UINT WM_ZHAPP_PERMISSION = WM_APP + 2;
static const UINT ID_TIMER_IDLE = 1;
static const UINT ID_TRAY_OPEN = 1001;
static const UINT ID_TRAY_COPY = 1002;
static const UINT ID_TRAY_INFO = 1003;
static const UINT ID_TRAY_KEEP_ALIVE = 1004;
static const UINT ID_TRAY_STOP = 1005;
static const UINT ID_TRAY_EXIT = 1006;
static const UINT ID_TRAY_REVOKE_PERMISSIONS = 1007;

static const DWORD DEFAULT_IDLE_SECONDS = 60 * 60;
static const ULONGLONG RESUME_GRACE_MILLISECONDS =
    (ULONGLONG)15 * 60 * 1000;
static const int DEFAULT_PORT = 0;
static const size_t MAX_REQUEST = 65536;
static const size_t MAX_PERMISSION_MANIFEST_BYTES = 64 * 1024;
static const wchar_t SHUTDOWN_LOG_NAME[] = L"zhapp-shutdown.log";

/* This is deliberately served by the native listener instead of the archive:
   an application cannot accidentally replace the keep-alive and recovery
   behavior by adding a member named __zhapp/runtime.js. */
static const char ZHAPP_RUNTIME_JS[] =
    "(function (global) {\n"
    "  'use strict';\n"
    "\n"
    "  var DEFAULT_IDLE_TIMEOUT_SECONDS = 60 * 60;\n"
    "  var DEFAULT_REQUEST_TIMEOUT_SECONDS = 10;\n"
    "  var PING_PATH = '/__zhapp/ping';\n"
    "  var RESTART_COMMAND_PATH = '/__zhapp/restart-command';\n"
    "  var hash = (global.location && global.location.hash) || '';\n"
    "  var metadata = {};\n"
    "  var token;\n"
    "  var idleTimeoutSeconds;\n"
    "  var pingIntervalSeconds;\n"
    "  var requestTimeoutSeconds;\n"
    "  var pingTimer = null;\n"
    "  var request = null;\n"
    "  var requestController = null;\n"
    "  var pendingVisibilityPing = false;\n"
    "  var running = false;\n"
    "  var restartRequest = null;\n"
    "  var restartCommandCache = null;\n"
    "  var callbacks = {};\n"
    "  var state = {\n"
    "    attempts: 0,\n"
    "    successes: 0,\n"
    "    failures: 0,\n"
    "    inFlight: false,\n"
    "    lastAttemptAt: null,\n"
    "    lastSuccessAt: null,\n"
    "    lastFailureAt: null\n"
    "  };\n"
    "\n"
    "  function positiveNumber(value, fallback) {\n"
    "    var number = Number(value);\n"
    "    return isFinite(number) && number > 0 ? number : fallback;\n"
    "  }\n"
    "\n"
    "  function decode(value) {\n"
    "    try { return decodeURIComponent(value.replace(/\\+/g, ' ')); }\n"
    "    catch (error) { return value; }\n"
    "  }\n"
    "\n"
    "  function readHash() {\n"
    "    var text = hash.charAt(0) === '#' ? hash.slice(1) : hash;\n"
    "    var parts = text ? text.split('&') : [];\n"
    "    var index;\n"
    "    var equals;\n"
    "    var name;\n"
    "    for (index = 0; index < parts.length; ++index) {\n"
    "      equals = parts[index].indexOf('=');\n"
    "      name = equals < 0 ? parts[index] : parts[index].slice(0, equals);\n"
    "      if (!name) continue;\n"
    "      metadata[decode(name)] = decode(equals < 0 ? '' : parts[index].slice(equals + 1));\n"
    "    }\n"
    "    token = metadata.zhapp_token || '';\n"
    "    idleTimeoutSeconds = positiveNumber(\n"
    "      metadata.zhapp_idle_timeout || metadata.zhapp_idle_seconds,\n"
    "      DEFAULT_IDLE_TIMEOUT_SECONDS);\n"
    "    pingIntervalSeconds = positiveNumber(\n"
    "      metadata.zhapp_ping_interval, idleTimeoutSeconds / 2);\n"
    "    requestTimeoutSeconds = positiveNumber(\n"
    "      metadata.zhapp_ping_timeout, DEFAULT_REQUEST_TIMEOUT_SECONDS);\n"
    "  }\n"
    "\n"
    "  function emit(name, detail) {\n"
    "    var event;\n"
    "    var listeners = callbacks[name] || [];\n"
    "    var index;\n"
    "    if (global.dispatchEvent && global.CustomEvent) {\n"
    "      event = new global.CustomEvent(name, { detail: detail });\n"
    "      global.dispatchEvent(event);\n"
    "    }\n"
    "    for (index = 0; index < listeners.length; ++index)\n"
    "      listeners[index](detail);\n"
    "  }\n"
    "\n"
    "  function on(name, callback) {\n"
    "    if (typeof callback !== 'function') return function () {};\n"
    "    if (!callbacks[name]) callbacks[name] = [];\n"
    "    callbacks[name].push(callback);\n"
    "    return function () { off(name, callback); };\n"
    "  }\n"
    "\n"
    "  function off(name, callback) {\n"
    "    var list = callbacks[name] || [];\n"
    "    var index = list.indexOf(callback);\n"
    "    if (index >= 0) list.splice(index, 1);\n"
    "  }\n"
    "\n"
    "  function snapshot() {\n"
    "    return {\n"
    "      running: running,\n"
    "      inFlight: state.inFlight,\n"
    "      attempts: state.attempts,\n"
    "      successes: state.successes,\n"
    "      failures: state.failures,\n"
    "      idleTimeoutSeconds: idleTimeoutSeconds,\n"
    "      pingIntervalSeconds: pingIntervalSeconds,\n"
    "      requestTimeoutSeconds: requestTimeoutSeconds,\n"
    "      restartCommandCached: restartCommandCache !== null,\n"
    "      lastAttemptAt: state.lastAttemptAt,\n"
    "      lastSuccessAt: state.lastSuccessAt,\n"
    "      lastFailureAt: state.lastFailureAt\n"
    "    };\n"
    "  }\n"
    "\n"
    "  function clearPingTimer() {\n"
    "    if (pingTimer !== null) {\n"
    "      global.clearTimeout(pingTimer);\n"
    "      pingTimer = null;\n"
    "    }\n"
    "  }\n"
    "\n"
    "  function schedulePing() {\n"
    "    clearPingTimer();\n"
    "    if (!running) return;\n"
    "    pingTimer = global.setTimeout(function () {\n"
    "      pingTimer = null;\n"
    "      ping('timer');\n"
    "    }, pingIntervalSeconds * 1000);\n"
    "  }\n"
    "\n"
    "  function ping(reason) {\n"
    "    var startedAt;\n"
    "    var controller;\n"
    "    var abortTimer;\n"
    "    var current;\n"
    "    if (!running) return global.Promise.resolve({ skipped: true });\n"
    "    if (request !== null) {\n"
    "      if (reason === 'visible') pendingVisibilityPing = true;\n"
    "      return request;\n"
    "    }\n"
    "    startedAt = Date.now();\n"
    "    state.attempts += 1;\n"
    "    state.lastAttemptAt = startedAt;\n"
    "    emit('zhapp:ping-start', { attempt: state.attempts, reason: reason, startedAt: startedAt });\n"
    "    controller = typeof global.AbortController === 'function' ? new global.AbortController() : null;\n"
    "    requestController = controller;\n"
    "    if (controller) abortTimer = global.setTimeout(function () { controller.abort(); }, requestTimeoutSeconds * 1000);\n"
    "    try {\n"
    "      current = global.fetch(PING_PATH, { method: 'GET', mode: 'same-origin', credentials: 'omit',\n"
    "        redirect: 'error', cache: 'no-store', referrerPolicy: 'no-referrer',\n"
    "        signal: controller ? controller.signal : undefined });\n"
    "    } catch (error) {\n"
    "      current = global.Promise.reject(error);\n"
    "    }\n"
    "    request = global.Promise.resolve(current).then(function (response) {\n"
    "      var finishedAt = Date.now();\n"
    "      if (!response || !response.ok) throw new Error('HTTP ' + (response ? response.status : 0));\n"
    "      state.successes += 1;\n"
    "      state.lastSuccessAt = finishedAt;\n"
    "      emit('zhapp:ping-success', { attempt: state.attempts, status: response.status,\n"
    "        startedAt: startedAt, finishedAt: finishedAt });\n"
    "      return { ok: true, status: response.status };\n"
    "    }, function (error) {\n"
    "      var finishedAt = Date.now();\n"
    "      state.failures += 1;\n"
    "      state.lastFailureAt = finishedAt;\n"
    "      emit('zhapp:ping-failure', { attempt: state.attempts, error: error,\n"
    "        startedAt: startedAt, finishedAt: finishedAt });\n"
    "      return { ok: false, error: error };\n"
    "    });\n"
    "    state.inFlight = true;\n"
    "    request.then(function () {\n"
    "      if (abortTimer) global.clearTimeout(abortTimer);\n"
    "      state.inFlight = false;\n"
    "      requestController = null;\n"
    "      request = null;\n"
    "      if (running && pendingVisibilityPing) {\n"
    "        pendingVisibilityPing = false;\n"
    "        ping('visible');\n"
    "      } else {\n"
    "        schedulePing();\n"
    "      }\n"
    "    });\n"
    "    return request;\n"
    "  }\n"
    "\n"
    "  function restartCommand() {\n"
    "    var authorizationToken;\n"
    "    var current;\n"
    "    if (restartCommandCache !== null) return global.Promise.resolve(restartCommandCache);\n"
    "    if (restartRequest !== null) return restartRequest;\n"
    "    if (!token) return global.Promise.reject(new Error('No launch token'));\n"
    "    authorizationToken = token;\n"
    "    try {\n"
    "      current = global.fetch(RESTART_COMMAND_PATH, {\n"
    "        method: 'GET', mode: 'same-origin', credentials: 'omit', redirect: 'error',\n"
    "        cache: 'no-store', referrerPolicy: 'no-referrer',\n"
    "        headers: { Authorization: 'Bearer ' + authorizationToken }\n"
    "      });\n"
    "    } catch (error) {\n"
    "      current = global.Promise.reject(error);\n"
    "    }\n"
    "    restartRequest = global.Promise.resolve(current).then(function (response) {\n"
    "      if (!response || !response.ok) throw new Error('HTTP ' + (response ? response.status : 0));\n"
    "      return response.text();\n"
    "    }).then(function (command) {\n"
    "      restartCommandCache = command;\n"
    "      restartRequest = null;\n"
    "      emit('zhapp:restart-command', { command: command });\n"
    "      return command;\n"
    "    }, function (error) {\n"
    "      restartRequest = null;\n"
    "      emit('zhapp:restart-command-failure', { error: error });\n"
    "      throw error;\n"
    "    });\n"
    "    return restartRequest;\n"
    "  }\n"
    "\n"
    "  function start() {\n"
    "    if (running) return request || global.Promise.resolve({ alreadyRunning: true });\n"
    "    running = true;\n"
    "    emit('zhapp:runtime-start', snapshot());\n"
    "    return ping('startup');\n"
    "  }\n"
    "\n"
    "  function stop() {\n"
    "    running = false;\n"
    "    pendingVisibilityPing = false;\n"
    "    clearPingTimer();\n"
    "    if (requestController) requestController.abort();\n"
    "    emit('zhapp:runtime-stop', snapshot());\n"
    "  }\n"
    "\n"
    "  readHash();\n"
    "  if (global.document && global.document.addEventListener) {\n"
    "    global.document.addEventListener('visibilitychange', function () {\n"
    "      if (global.document.visibilityState === 'visible') {\n"
    "        clearPingTimer();\n"
    "        if (request !== null) pendingVisibilityPing = true;\n"
    "        else ping('visible');\n"
    "      }\n"
    "      emit('zhapp:visibility', { state: global.document.visibilityState });\n"
    "    });\n"
    "  }\n"
    "  global.zhappRuntime = {\n"
    "    version: 1,\n"
    "    metadata: { idleTimeoutSeconds: idleTimeoutSeconds, pingIntervalSeconds: pingIntervalSeconds,\n"
    "      requestTimeoutSeconds: requestTimeoutSeconds, hasToken: !!token },\n"
    "    start: start,\n"
    "    stop: stop,\n"
    "    ping: function () { return ping('manual'); },\n"
    "    getRestartCommand: restartCommand,\n"
    "    getState: snapshot,\n"
    "    on: on,\n"
    "    off: off\n"
    "  };\n"
    "  start();\n"
    "  if (token) restartCommand().then(function () {}, function () {});\n"
    "}(window));\n";

enum ShutdownReason
{
    SHUTDOWN_REASON_NONE,
    SHUTDOWN_REASON_IDLE_TIMEOUT,
    SHUTDOWN_REASON_TRAY_STOP,
    SHUTDOWN_REASON_TRAY_EXIT,
    SHUTDOWN_REASON_WINDOW_CLOSE,
    SHUTDOWN_REASON_MESSAGE_QUIT,
    SHUTDOWN_REASON_MESSAGE_ERROR,
    SHUTDOWN_REASON_SYSTEM_SHUTDOWN,
    SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE,
    SHUTDOWN_REASON_STARTUP_WINDOW_FAILURE
};

struct Options
{
    wchar_t contentPath[MAX_PATH * 4];
    wchar_t readyFile[MAX_PATH * 4];
    char resumeToken[64];
    int port;
    DWORD idleSeconds;
    bool noBrowser;
    bool hasContent;
    bool hasResumeToken;
    bool fsGateway;
    bool hasReadyFile;

    Options() : port(DEFAULT_PORT), idleSeconds(DEFAULT_IDLE_SECONDS),
                noBrowser(false), hasContent(false), hasResumeToken(false),
                fsGateway(true), hasReadyFile(false)
    {
        contentPath[0] = 0;
        readyFile[0] = 0;
        resumeToken[0] = 0;
    }
};

struct NormalizedPath
{
    char value[260];
    bool trailingSlash;
};

class ZhappServer;

struct RequestContext
{
    ZhappServer *server;
    SOCKET socket;
};

static bool send_all(SOCKET socket, const char *data, size_t size)
{
    while (size)
    {
        int sent = send(socket, data, (int)(size > 32768 ? 32768 : size), 0);
        if (sent == SOCKET_ERROR || sent <= 0)
            return false;
        data += sent;
        size -= (size_t)sent;
    }
    return true;
}

static bool send_text(SOCKET socket, const char *text)
{
    return send_all(socket, text, strlen(text));
}

static bool ascii_equal_ci(const char *a, const char *b)
{
    while (*a && *b)
    {
        char ca = *a++;
        char cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + 'a' - 'A');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + 'a' - 'A');
        if (ca != cb)
            return false;
    }
    return *a == 0 && *b == 0;
}

static bool ascii_starts_ci(const char *value, const char *prefix)
{
    while (*prefix)
    {
        char a = *value++;
        char b = *prefix++;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 'a' - 'A');
        if (b >= 'A' && b <= 'Z') b = (char)(b + 'a' - 'A');
        if (a != b)
            return false;
    }
    return true;
}

static const char *mime_type(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot)
        return "application/octet-stream";
    if (ascii_equal_ci(dot, ".html") || ascii_equal_ci(dot, ".htm"))
        return "text/html; charset=utf-8";
    if (ascii_equal_ci(dot, ".css"))
        return "text/css; charset=utf-8";
    if (ascii_equal_ci(dot, ".js"))
        return "application/javascript; charset=utf-8";
    if (ascii_equal_ci(dot, ".json"))
        return "application/json; charset=utf-8";
    if (ascii_equal_ci(dot, ".txt"))
        return "text/plain; charset=utf-8";
    if (ascii_equal_ci(dot, ".xml"))
        return "application/xml; charset=utf-8";
    if (ascii_equal_ci(dot, ".svg"))
        return "image/svg+xml";
    if (ascii_equal_ci(dot, ".png"))
        return "image/png";
    if (ascii_equal_ci(dot, ".jpg") || ascii_equal_ci(dot, ".jpeg"))
        return "image/jpeg";
    if (ascii_equal_ci(dot, ".gif"))
        return "image/gif";
    if (ascii_equal_ci(dot, ".ico"))
        return "image/x-icon";
    if (ascii_equal_ci(dot, ".wasm"))
        return "application/wasm";
    if (ascii_equal_ci(dot, ".pdf"))
        return "application/pdf";
    return "application/octet-stream";
}

static bool wide_ascii_equal_ci(const wchar_t *a, const wchar_t *b)
{
    while (*a && *b)
    {
        wchar_t ca = *a++;
        wchar_t cb = *b++;
        if (ca >= L'A' && ca <= L'Z') ca = (wchar_t)(ca + L'a' - L'A');
        if (cb >= L'A' && cb <= L'Z') cb = (wchar_t)(cb + L'a' - L'A');
        if (ca != cb)
            return false;
    }
    return *a == 0 && *b == 0;
}

static bool is_single_html_file(LPCWSTR path)
{
    LPCWSTR dot = wcsrchr(path, L'.');
    return dot && (wide_ascii_equal_ci(dot, L".html") ||
                   wide_ascii_equal_ci(dot, L".htm"));
}

static int hex_value(char ch)
{
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static bool normalize_url_path(const char *uri, NormalizedPath *result)
{
    char decoded[260];
    size_t input = 0;
    size_t output = 0;
    size_t i;
    size_t segmentStart;

    result->value[0] = 0;
    result->trailingSlash = false;
    if (!uri || uri[0] != '/')
        return false;

    while (uri[input] && uri[input] != '?' && uri[input] != '#')
    {
        unsigned char ch = (unsigned char)uri[input++];
        if (ch == '%')
        {
            int high;
            int low;
            if (!uri[input] || !uri[input + 1])
                return false;
            high = hex_value(uri[input++]);
            low = hex_value(uri[input++]);
            if (high < 0 || low < 0)
                return false;
            ch = (unsigned char)((high << 4) | low);
        }
        if (ch == '\\' || ch < 0x20 || ch == 0x7f)
            return false;
        if (output + 1 >= sizeof(decoded))
            return false;
        decoded[output++] = (char)ch;
    }
    if (output && decoded[output - 1] == '/')
        result->trailingSlash = true;
    decoded[output] = 0;

    /* Build a canonical relative path and reject traversal instead of
       attempting to interpret it as a host filesystem path. */
    i = 0;
    while (i < output)
    {
        while (i < output && decoded[i] == '/')
            ++i;
        segmentStart = i;
        while (i < output && decoded[i] != '/')
            ++i;
        if (i == segmentStart)
            continue;
        decoded[i] = 0;
        if (strcmp(decoded + segmentStart, ".") == 0)
            continue;
        if (strcmp(decoded + segmentStart, "..") == 0)
            return false;
        if (result->value[0])
        {
            size_t length = strlen(result->value);
            if (length + 1 >= sizeof(result->value))
                return false;
            result->value[length] = '/';
            result->value[length + 1] = 0;
        }
        if (strlen(result->value) + strlen(decoded + segmentStart) + 1 >=
            sizeof(result->value))
            return false;
        strcat(result->value, decoded + segmentStart);
        ++i;
    }
    return true;
}

static bool parse_request_line(const char *request, char *method,
                               size_t methodCapacity, char *target,
                               size_t targetCapacity)
{
    const char *firstSpace = strchr(request, ' ');
    const char *secondSpace;
    size_t methodLength;
    size_t targetLength;

    if (!firstSpace)
        return false;
    secondSpace = strchr(firstSpace + 1, ' ');
    if (!secondSpace)
        return false;
    methodLength = (size_t)(firstSpace - request);
    targetLength = (size_t)(secondSpace - firstSpace - 1);
    if (!methodLength || methodLength >= methodCapacity ||
        !targetLength || targetLength >= targetCapacity)
        return false;
    CopyMemory(method, request, methodLength);
    method[methodLength] = 0;
    CopyMemory(target, firstSpace + 1, targetLength);
    target[targetLength] = 0;
    if (!ascii_starts_ci(secondSpace + 1, "HTTP/1."))
        return false;
    return true;
}

static bool ascii_equal_span_ci(const char *value, size_t length,
                                const char *expected)
{
    size_t i;
    if (strlen(expected) != length)
        return false;
    for (i = 0; i < length; ++i)
    {
        char a = value[i];
        char b = expected[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 'a' - 'A');
        if (b >= 'A' && b <= 'Z') b = (char)(b + 'a' - 'A');
        if (a != b)
            return false;
    }
    return true;
}

static bool request_authorization(const char *request, char *value,
                                  size_t capacity)
{
    const char *line;

    if (!request || !value || !capacity)
        return false;
    value[0] = 0;
    line = strchr(request, '\n');
    if (!line)
        return false;
    ++line;
    while (*line)
    {
        const char *lineEnd = strchr(line, '\n');
        const char *colon;
        const char *nameEnd;
        const char *valueStart;
        const char *valueEnd;
        size_t length;
        if (!lineEnd)
            return false;
        if (lineEnd == line || (lineEnd == line + 1 && line[0] == '\r'))
            return false;
        colon = strchr(line, ':');
        if (colon && colon < lineEnd)
        {
            nameEnd = colon;
            while (nameEnd > line &&
                   (nameEnd[-1] == ' ' || nameEnd[-1] == '\t'))
                --nameEnd;
            if (ascii_equal_span_ci(line, (size_t)(nameEnd - line),
                                    "Authorization"))
            {
                valueStart = colon + 1;
                while (valueStart < lineEnd &&
                       (*valueStart == ' ' || *valueStart == '\t'))
                    ++valueStart;
                valueEnd = lineEnd;
                if (valueEnd > valueStart && valueEnd[-1] == '\r')
                    --valueEnd;
                while (valueEnd > valueStart &&
                       (valueEnd[-1] == ' ' || valueEnd[-1] == '\t'))
                    --valueEnd;
                length = (size_t)(valueEnd - valueStart);
                if (length >= capacity)
                    return false;
                CopyMemory(value, valueStart, length);
                value[length] = 0;
                return true;
            }
        }
        line = lineEnd + 1;
    }
    return false;
}

static bool constant_time_equal_text(const char *first, const char *second)
{
    size_t firstLength = strlen(first);
    size_t secondLength = strlen(second);
    size_t length = firstLength > secondLength ? firstLength : secondLength;
    size_t i;
    unsigned int different = (unsigned int)(firstLength ^ secondLength);
    for (i = 0; i < length; ++i)
    {
        unsigned char a = i < firstLength ? (unsigned char)first[i] : 0;
        unsigned char b = i < secondLength ? (unsigned char)second[i] : 0;
        different |= (unsigned int)(a ^ b);
    }
    return different == 0;
}

static bool wide_to_utf8_text(LPCWSTR value, char *buffer, int capacity)
{
    return WideCharToMultiByte(CP_UTF8, 0, value, -1, buffer, capacity, 0, 0) != 0;
}

static bool utf8_to_wide_text(const char *value, LPWSTR buffer, int capacity)
{
    return MultiByteToWideChar(CP_UTF8, 0, value, -1, buffer, capacity) != 0;
}

static bool write_ready_file(LPCWSTR path, const char *url)
{
    HANDLE file;
    DWORD written;
    file = CreateFileW(path, GENERIC_WRITE, 0, 0, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    written = 0;
    if (!WriteFile(file, url, (DWORD)strlen(url), &written, 0) ||
        written != (DWORD)strlen(url))
    {
        CloseHandle(file);
        return false;
    }
    CloseHandle(file);
    return true;
}

/* QueryUnbiasedInterruptTime advances only while Windows is running.  Unlike
   wall-clock time or the ordinary interrupt-time counter, it excludes sleep
   and hibernation.  That distinction lets the browser's next keep-alive ping
   win after a suspended machine resumes instead of expiring the server
   before the browser has a chance to run its timer. */
static ULONGLONG active_time_milliseconds()
{
    ULONGLONG value = 0;
    if (!QueryUnbiasedInterruptTime(&value))
        return 0;
    return value / 10000;
}

static void delete_ready_file(LPCWSTR path)
{
    if (path && path[0])
        DeleteFileW(path);
}

class ZhappServer
{
public:
    ZhappServer();
    ~ZhappServer();

    bool Start(LPCWSTR contentPath, int requestedPort, DWORD idleSeconds);
    void Stop();
    bool IsRunning() const;
    int Port() const;
    LONG ActiveRequests() const;
    bool ShouldExpire(ULONGLONG now) const;
    void OnResume(ULONGLONG now);
    const char *Url() const;
    LPCWSTR ExecutablePath() const;
    const char *ArchiveRoot() const;
    const char *ArchiveIndex() const;
    LPCWSTR ArchivePath() const;
    bool IsSingleFile() const;
    bool BuildZipCrcManifest(ByteBuffer *manifest) const;
    bool ReadEntrypointPermissionManifest(ByteBuffer *manifest,
                                          bool *present) const;
    void SetFsGateway(ZhappFsGateway *gateway);
    void HandleConnection(SOCKET socket);

private:
    SOCKET listenSocket_;
    HANDLE stopEvent_;
    HANDLE acceptThread_;
    HANDLE allIdleEvent_;
    volatile LONG activeRequests_;
    volatile LONG stopping_;
    volatile LONGLONG lastRequestTimeMs_;
    volatile LONGLONG resumeGraceUntilMs_;
    DWORD idleSeconds_;
    int port_;
    bool singleFile_;
    ZhappFsGateway *fsGateway_;
    char url_[128];
    wchar_t executablePath_[MAX_PATH * 4];
    wchar_t archivePath_[MAX_PATH * 4];
    ZipArchive archive_;

    static DWORD WINAPI AcceptThreadEntry(LPVOID parameter);
    static DWORD WINAPI RequestThreadEntry(LPVOID parameter);
    void AcceptLoop();
    void RequestLoop(SOCKET socket);
    void HandleRequest(SOCKET socket, const char *request, size_t length);
    bool SendError(SOCKET socket, int code, const char *reason,
                   const char *message);
    bool SendRuntime(SOCKET socket, const char *method);
    bool SendKeepAlive(SOCKET socket);
    bool SendRestartCommand(SOCKET socket);
    bool BuildRestartCommand(char *buffer, size_t capacity) const;
    bool SendRedirect(SOCKET socket, const char *location);
    bool SendFile(SOCKET socket, const char *name, const char *method);
    bool SendSingleFile(SOCKET socket, const char *method);
    bool SendDirectory(SOCKET socket, const char *directory,
                       const char *method);
    static size_t SendZipData(void *opaque, mz_uint64 offset,
                              const void *data, size_t size);

    ZhappServer(const ZhappServer &);
    ZhappServer &operator=(const ZhappServer &);
};

ZhappServer::ZhappServer() : listenSocket_(INVALID_SOCKET), stopEvent_(0),
                              acceptThread_(0), allIdleEvent_(0),
                              activeRequests_(0), stopping_(0),
                              lastRequestTimeMs_(0), resumeGraceUntilMs_(0),
                              idleSeconds_(DEFAULT_IDLE_SECONDS),
                              port_(0), singleFile_(false), fsGateway_(0)
{
    url_[0] = 0;
    executablePath_[0] = 0;
    archivePath_[0] = 0;
}

ZhappServer::~ZhappServer()
{
    Stop();
}

bool ZhappServer::Start(LPCWSTR contentPath, int requestedPort,
                        DWORD idleSeconds)
{
    WSADATA data;
    SOCKADDR_IN address;
    wchar_t fullContentPath[MAX_PATH * 4];
    DWORD contentLength;
    DWORD executableLength;
    int addressLength;
    u_long nonBlocking = 1;
    char portText[16];

    if (listenSocket_ != INVALID_SOCKET || !contentPath || !contentPath[0])
        return false;
    contentLength = GetFullPathNameW(contentPath,
                                     sizeof(fullContentPath) /
                                     sizeof(fullContentPath[0]),
                                     fullContentPath, 0);
    executableLength = GetModuleFileNameW(0, executablePath_,
                                          sizeof(executablePath_) /
                                          sizeof(executablePath_[0]));
    if (!contentLength || contentLength >= sizeof(fullContentPath) /
                          sizeof(fullContentPath[0]) ||
        !executableLength || executableLength >= sizeof(executablePath_) /
                             sizeof(executablePath_[0]))
    {
        executablePath_[0] = 0;
        return false;
    }
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0)
        return false;
    contentPath = fullContentPath;
    singleFile_ = is_single_html_file(contentPath);
    if (singleFile_)
    {
        HANDLE file = CreateFileW(contentPath, GENERIC_READ, FILE_SHARE_READ,
                                  0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
        if (file == INVALID_HANDLE_VALUE)
        {
            singleFile_ = false;
            WSACleanup();
            return false;
        }
        CloseHandle(file);
    }
    else if (!archive_.Open(contentPath))
    {
        WSACleanup();
        return false;
    }

    listenSocket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listenSocket_ == INVALID_SOCKET)
    {
        archive_.Close();
        singleFile_ = false;
        WSACleanup();
        return false;
    }
    ZeroMemory(&address, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons((u_short)requestedPort);
    if (bind(listenSocket_, (SOCKADDR *)&address, sizeof(address)) == SOCKET_ERROR ||
        listen(listenSocket_, 16) == SOCKET_ERROR ||
        ioctlsocket(listenSocket_, FIONBIO, &nonBlocking) == SOCKET_ERROR)
    {
        closesocket(listenSocket_);
        listenSocket_ = INVALID_SOCKET;
        archive_.Close();
        singleFile_ = false;
        WSACleanup();
        return false;
    }

    addressLength = sizeof(address);
    if (getsockname(listenSocket_, (SOCKADDR *)&address, &addressLength) == SOCKET_ERROR)
    {
        closesocket(listenSocket_);
        listenSocket_ = INVALID_SOCKET;
        archive_.Close();
        singleFile_ = false;
        WSACleanup();
        return false;
    }
    port_ = ntohs(address.sin_port);
    _itoa(port_, portText, 10);
    strcpy(url_, "http://127.0.0.1:");
    strcat(url_, portText);
    strcat(url_, "/");

    wcsncpy(archivePath_, contentPath,
            sizeof(archivePath_) / sizeof(archivePath_[0]) - 1);
    archivePath_[sizeof(archivePath_) / sizeof(archivePath_[0]) - 1] = 0;
    idleSeconds_ = idleSeconds ? idleSeconds : DEFAULT_IDLE_SECONDS;
    InterlockedExchange64(&lastRequestTimeMs_,
                           (LONGLONG)active_time_milliseconds());
    InterlockedExchange64(&resumeGraceUntilMs_, 0);
    activeRequests_ = 0;
    stopping_ = 0;
    stopEvent_ = CreateEventW(0, TRUE, FALSE, 0);
    allIdleEvent_ = CreateEventW(0, TRUE, TRUE, 0);
    if (!stopEvent_ || !allIdleEvent_)
    {
        Stop();
        return false;
    }
    acceptThread_ = CreateThread(0, 0, AcceptThreadEntry, this, 0, 0);
    if (!acceptThread_)
    {
        Stop();
        return false;
    }
    return true;
}

void ZhappServer::Stop()
{
    HANDLE acceptThread;
    HANDLE idleEvent;

    if (InterlockedExchange(&stopping_, 1) == 0)
    {
        if (stopEvent_)
            SetEvent(stopEvent_);
        if (listenSocket_ != INVALID_SOCKET)
        {
            closesocket(listenSocket_);
            listenSocket_ = INVALID_SOCKET;
        }
    }

    acceptThread = acceptThread_;
    acceptThread_ = 0;
    if (acceptThread)
    {
        WaitForSingleObject(acceptThread, 5000);
        CloseHandle(acceptThread);
    }
    idleEvent = allIdleEvent_;
    if (idleEvent)
        WaitForSingleObject(idleEvent, 5000);
    allIdleEvent_ = 0;
    if (idleEvent)
        CloseHandle(idleEvent);
    if (stopEvent_)
    {
        CloseHandle(stopEvent_);
        stopEvent_ = 0;
    }
    archive_.Close();
    singleFile_ = false;
    if (WSACleanup() == SOCKET_ERROR)
    {
        /* WSAStartup may not have completed if Start failed early. */
    }
    port_ = 0;
    url_[0] = 0;
}

bool ZhappServer::IsRunning() const
{
    return listenSocket_ != INVALID_SOCKET && !stopping_;
}

int ZhappServer::Port() const
{
    return port_;
}

LPCWSTR ZhappServer::ExecutablePath() const
{
    return executablePath_;
}

LONG ZhappServer::ActiveRequests() const
{
    return activeRequests_;
}

bool ZhappServer::ShouldExpire(ULONGLONG now) const
{
    ULONGLONG last = (ULONGLONG)InterlockedCompareExchange64(
        const_cast<volatile LONGLONG *>(&lastRequestTimeMs_), 0, 0);
    ULONGLONG graceUntil = (ULONGLONG)InterlockedCompareExchange64(
        const_cast<volatile LONGLONG *>(&resumeGraceUntilMs_), 0, 0);
    ULONGLONG elapsed;
    if (now < graceUntil)
        return false;
    if (now < last)
        return false;
    elapsed = now - last;
    return idleSeconds_ && activeRequests_ == 0 &&
           elapsed >= (ULONGLONG)idleSeconds_ * 1000;
}

void ZhappServer::OnResume(ULONGLONG now)
{
    InterlockedExchange64(&resumeGraceUntilMs_,
                           (LONGLONG)(now + RESUME_GRACE_MILLISECONDS));
}

bool ZhappServer::BuildRestartCommand(char *buffer, size_t capacity) const
{
    char executableUtf8[MAX_PATH * 8];
    char contentUtf8[MAX_PATH * 8];
    int length;

    if (!buffer || capacity < 2 || !executablePath_[0] || !archivePath_[0] ||
        !wide_to_utf8_text(executablePath_, executableUtf8,
                           sizeof(executableUtf8)) ||
        !wide_to_utf8_text(archivePath_, contentUtf8, sizeof(contentUtf8)))
        return false;
    length = _snprintf(buffer, capacity - 1,
                       "\"%s\" \"%s\" --port %d --no-browser "
                       "--idle-timeout %lu --resume-token\r\n",
                       executableUtf8, contentUtf8, port_,
                       (unsigned long)idleSeconds_);
    if (length < 0 || (size_t)length >= capacity)
        return false;
    buffer[length] = 0;
    return true;
}

const char *ZhappServer::Url() const
{
    return url_;
}

const char *ZhappServer::ArchiveRoot() const
{
    return archive_.RootPrefix();
}

const char *ZhappServer::ArchiveIndex() const
{
    return archive_.RootIndex();
}

LPCWSTR ZhappServer::ArchivePath() const
{
    return archivePath_;
}

bool ZhappServer::IsSingleFile() const
{
    return singleFile_;
}

bool ZhappServer::BuildZipCrcManifest(ByteBuffer *manifest) const
{
    return !singleFile_ && archive_.BuildCrcManifest(manifest);
}

static bool ascii_extension_equal(const char *value, const char *extension)
{
    while (*value && *extension)
    {
        char a = *value++;
        char b = *extension++;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 'a' - 'A');
        if (b >= 'A' && b <= 'Z') b = (char)(b + 'a' - 'A');
        if (a != b) return false;
    }
    return *value == 0 && *extension == 0;
}

static bool permission_member_name(const char *entry, char *result,
                                   size_t capacity)
{
    const char *dot;
    size_t stemLength;
    if (!entry || !result || capacity < 2)
        return false;
    dot = strrchr(entry, '.');
    if (!dot || (!ascii_extension_equal(dot, ".html") &&
                 !ascii_extension_equal(dot, ".htm")))
        return false;
    stemLength = (size_t)(dot - entry);
    if (stemLength + strlen(".permissions") + 1 > capacity)
        return false;
    CopyMemory(result, entry, stemLength);
    strcpy(result + stemLength, ".permissions");
    return true;
}

static bool permission_sidecar_path(LPCWSTR entry, wchar_t *result,
                                    size_t capacity)
{
    const wchar_t *dot;
    size_t stemLength;
    if (!entry || !result || capacity < 2)
        return false;
    dot = wcsrchr(entry, L'.');
    if (!dot || (_wcsicmp(dot, L".html") != 0 &&
                 _wcsicmp(dot, L".htm") != 0))
        return false;
    stemLength = (size_t)(dot - entry);
    if (stemLength + wcslen(L".permissions") + 1 > capacity)
        return false;
    CopyMemory(result, entry, stemLength * sizeof(wchar_t));
    wcscpy(result + stemLength, L".permissions");
    return true;
}

static bool read_permission_sidecar_file(LPCWSTR path, ByteBuffer *manifest,
                                         bool *present)
{
    HANDLE file;
    LARGE_INTEGER size;
    char buffer[4096];
    if (!path || !manifest || !present)
        return false;
    manifest->Clear();
    *present = false;
    file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, 0, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
    }
    *present = true;
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 ||
        (unsigned __int64)size.QuadPart > MAX_PERMISSION_MANIFEST_BYTES)
    {
        CloseHandle(file);
        return false;
    }
    while (size.QuadPart > 0)
    {
        DWORD requested = (DWORD)(size.QuadPart > sizeof(buffer) ?
                                  sizeof(buffer) : size.QuadPart);
        DWORD read = 0;
        if (!ReadFile(file, buffer, requested, &read, 0) || !read ||
            !manifest->Append(buffer, read))
        {
            CloseHandle(file);
            return false;
        }
        size.QuadPart -= read;
    }
    CloseHandle(file);
    return true;
}

struct PermissionManifest
{
    unsigned long access;
    unsigned long scope;
    bool present;

    PermissionManifest() : access(0), scope(0), present(false) {}
};

static void trim_permission_text(const std::string &source, size_t *begin,
                                 size_t *end)
{
    while (*begin < *end && (source[*begin] == ' ' ||
                             source[*begin] == '\t'))
        ++*begin;
    while (*end > *begin && (source[*end - 1] == ' ' ||
                             source[*end - 1] == '\t'))
        --*end;
}

static bool permission_slice_equal(const std::string &source, size_t begin,
                                   size_t end, const char *value)
{
    size_t length = strlen(value);
    return end >= begin && end - begin == length &&
           memcmp(source.data() + begin, value, length) == 0;
}

static bool parse_permission_manifest(const ByteBuffer &bytes,
                                     PermissionManifest *manifest)
{
    std::string text;
    size_t offset;
    size_t textStart;
    bool haveRead = false;
    bool haveWrite = false;
    bool haveScope = false;
    bool read = false;
    bool write = false;
    if (!manifest || !bytes.Data() || !bytes.Size())
        return false;
    text.assign(bytes.Data(), bytes.Size());
    textStart = 0;
    if (text.size() >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        textStart = 3;
    offset = textStart;
    while (offset < text.size())
    {
        size_t lineEnd = offset;
        size_t begin = offset;
        size_t end;
        size_t equal;
        bool parsedBool;
        while (lineEnd < text.size() && text[lineEnd] != '\n')
            ++lineEnd;
        end = lineEnd;
        if (end > begin && text[end - 1] == '\r') --end;
        trim_permission_text(text, &begin, &end);
        if (begin != end && text[begin] != '#')
        {
            equal = begin;
            while (equal < end && text[equal] != '=')
                ++equal;
            if (equal >= end)
                return false;
            {
                size_t keyBegin = begin;
                size_t keyEnd = equal;
                size_t valueBegin = equal + 1;
                size_t valueEnd = end;
                trim_permission_text(text, &keyBegin, &keyEnd);
                trim_permission_text(text, &valueBegin, &valueEnd);
                if (keyBegin == keyEnd || valueBegin == valueEnd)
                    return false;
                if (permission_slice_equal(text, keyBegin, keyEnd, "read"))
                {
                    if (haveRead || valueEnd - valueBegin > 5)
                        return false;
                    parsedBool = permission_slice_equal(text, valueBegin,
                                                        valueEnd, "true");
                    if (!parsedBool && !permission_slice_equal(text, valueBegin,
                                                               valueEnd, "false"))
                        return false;
                    read = parsedBool;
                    haveRead = true;
                }
                else if (permission_slice_equal(text, keyBegin, keyEnd, "write"))
                {
                    if (haveWrite || valueEnd - valueBegin > 5)
                        return false;
                    parsedBool = permission_slice_equal(text, valueBegin,
                                                        valueEnd, "true");
                    if (!parsedBool && !permission_slice_equal(text, valueBegin,
                                                               valueEnd, "false"))
                        return false;
                    write = parsedBool;
                    haveWrite = true;
                }
                else if (permission_slice_equal(text, keyBegin, keyEnd, "scope"))
                {
                    if (haveScope)
                        return false;
                    if (permission_slice_equal(text, valueBegin, valueEnd,
                                               "content_folder"))
                        manifest->scope = ZhappFsGateway::PermissionFolder;
                    else if (permission_slice_equal(text, valueBegin, valueEnd,
                                                    "all_fixed_local_drives"))
                        manifest->scope = ZhappFsGateway::PermissionAllFixedLocalDrives;
                    else
                        return false;
                    haveScope = true;
                }
                else
                    return false;
            }
        }
        offset = lineEnd < text.size() ? lineEnd + 1 : text.size();
    }
    if (!haveRead || !haveWrite || !haveScope)
        return false;
    manifest->access = (read ? ZhappFsGateway::PermissionRead : 0) |
                       (write ? ZhappFsGateway::PermissionWrite : 0);
    manifest->present = true;
    return true;
}

bool ZhappServer::ReadEntrypointPermissionManifest(ByteBuffer *manifest,
                                                    bool *present) const
{
    char index[260];
    char member[260];
    wchar_t sidecar[MAX_PATH * 4];
    if (!manifest || !present)
        return false;
    if (singleFile_)
    {
        if (!permission_sidecar_path(archivePath_, sidecar,
                                     sizeof(sidecar) / sizeof(sidecar[0])))
            return false;
        return read_permission_sidecar_file(sidecar, manifest, present);
    }
    if (!archive_.FindIndex(archive_.RootPrefix(), index, sizeof(index)))
    {
        manifest->Clear();
        *present = false;
        return true;
    }
    if (!permission_member_name(index, member, sizeof(member)))
        return false;
    return archive_.ReadEntry(member, true, manifest,
                              MAX_PERMISSION_MANIFEST_BYTES, present);
}

void ZhappServer::SetFsGateway(ZhappFsGateway *gateway)
{
    fsGateway_ = gateway;
}

DWORD WINAPI ZhappServer::AcceptThreadEntry(LPVOID parameter)
{
    ((ZhappServer *)parameter)->AcceptLoop();
    return 0;
}

DWORD WINAPI ZhappServer::RequestThreadEntry(LPVOID parameter)
{
    RequestContext *context = (RequestContext *)parameter;
    context->server->RequestLoop(context->socket);
    HeapFree(GetProcessHeap(), 0, context);
    return 0;
}

void ZhappServer::AcceptLoop()
{
    while (!stopping_)
    {
        SOCKET client = accept(listenSocket_, 0, 0);
        if (client == INVALID_SOCKET)
        {
            if (stopping_)
                break;
            Sleep(50);
            continue;
        }
        {
            /* accept() inherits the listener's nonblocking mode on Winsock.
               Workers use blocking recv/send loops; otherwise backpressure
               on a large response returns WSAEWOULDBLOCK and truncates it. */
            u_long blocking = 0;
            if (ioctlsocket(client, FIONBIO, &blocking) == SOCKET_ERROR)
            {
                closesocket(client);
                continue;
            }
            RequestContext *context = (RequestContext *)HeapAlloc(
                GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(RequestContext));
            HANDLE thread;
            if (!context)
            {
                closesocket(client);
                continue;
            }
            context->server = this;
            context->socket = client;
            thread = CreateThread(0, 0, RequestThreadEntry, context, 0, 0);
            if (!thread)
            {
                closesocket(client);
                HeapFree(GetProcessHeap(), 0, context);
                continue;
            }
            CloseHandle(thread);
        }
    }
}

static bool request_targets_fs_gateway(const char *request)
{
    const char *space = strchr(request, ' ');
    if (!space)
        return false;
    return ascii_starts_ci(space + 1, "/__zhapp/fs/v1/");
}

void ZhappServer::RequestLoop(SOCKET socket)
{
    char request[MAX_REQUEST + 1];
    size_t used = 0;
    bool complete = false;
    int received;

    InterlockedIncrement(&activeRequests_);
    ResetEvent(allIdleEvent_);
    InterlockedExchange64(&lastRequestTimeMs_,
                          (LONGLONG)active_time_milliseconds());
    while (used < MAX_REQUEST)
    {
        received = recv(socket, request + used, (int)(MAX_REQUEST - used), 0);
        if (received <= 0)
            break;
        used += (size_t)received;
        request[used] = 0;
        if (strstr(request, "\r\n\r\n") || strstr(request, "\n\n"))
        {
            complete = true;
            break;
        }
    }
    if (complete)
    {
        if (fsGateway_ && request_targets_fs_gateway(request))
            fsGateway_->HandleRequest(socket, request, used);
        else
            HandleRequest(socket, request, used);
    }
    shutdown(socket, SD_BOTH);
    closesocket(socket);
    if (InterlockedDecrement(&activeRequests_) == 0)
        SetEvent(allIdleEvent_);
}

bool ZhappServer::SendError(SOCKET socket, int code, const char *reason,
                             const char *message)
{
    char response[1024];
    int length;
    length = _snprintf(response, sizeof(response) - 1,
                       "HTTP/1.1 %d %s\r\n"
                       "Content-Type: text/plain; charset=utf-8\r\n"
                       "Content-Length: %u\r\n"
                       "Connection: close\r\n\r\n%s",
                       code, reason, (unsigned)strlen(message), message);
    if (length < 0)
        return false;
    response[sizeof(response) - 1] = 0;
    return send_all(socket, response, (size_t)length);
}

bool ZhappServer::SendRuntime(SOCKET socket, const char *method)
{
    char header[512];
    int length;

    if (!ascii_equal_ci(method, "GET"))
        return SendError(socket, 405, "Method Not Allowed", "GET only\n");
    length = _snprintf(header, sizeof(header) - 1,
                       "HTTP/1.1 200 OK\r\n"
                       "Content-Type: application/javascript; charset=utf-8\r\n"
                       "Cache-Control: no-store\r\n"
                       "Pragma: no-cache\r\n"
                       "X-Content-Type-Options: nosniff\r\n"
                       "Content-Length: %u\r\n"
                       "Connection: close\r\n\r\n",
                       (unsigned)(sizeof(ZHAPP_RUNTIME_JS) - 1));
    if (length < 0 || (size_t)length >= sizeof(header))
        return false;
    header[sizeof(header) - 1] = 0;
    return send_all(socket, header, (size_t)length) &&
           send_all(socket, ZHAPP_RUNTIME_JS, sizeof(ZHAPP_RUNTIME_JS) - 1);
}

bool ZhappServer::SendRedirect(SOCKET socket, const char *location)
{
    char response[512];
    int length = _snprintf(response, sizeof(response) - 1,
                           "HTTP/1.1 301 Moved Permanently\r\n"
                           "Location: %s\r\nContent-Length: 0\r\n"
                           "Connection: close\r\n\r\n", location);
    if (length < 0)
        return false;
    response[sizeof(response) - 1] = 0;
    return send_all(socket, response, (size_t)length);
}

bool ZhappServer::SendKeepAlive(SOCKET socket)
{
    static const char RESPONSE[] =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 0\r\n"
        "Connection: close\r\n\r\n";
    return send_all(socket, RESPONSE, sizeof(RESPONSE) - 1);
}

bool ZhappServer::SendRestartCommand(SOCKET socket)
{
    char command[MAX_REQUEST];
    char header[512];
    int length;

    if (!BuildRestartCommand(command, sizeof(command)))
        return SendError(socket, 500, "Internal Server Error",
                         "Could not build restart command\n");
    length = _snprintf(header, sizeof(header) - 1,
                       "HTTP/1.1 200 OK\r\n"
                       "Content-Type: text/plain; charset=utf-8\r\n"
                       "Cache-Control: no-store\r\n"
                       "Content-Length: %u\r\n"
                       "Connection: close\r\n\r\n",
                       (unsigned)strlen(command));
    if (length < 0)
        return false;
    header[sizeof(header) - 1] = 0;
    return send_all(socket, header, (size_t)length) &&
           send_all(socket, command, strlen(command));
}

struct SocketOutput
{
    SOCKET socket;
    bool ok;
};

size_t ZhappServer::SendZipData(void *opaque, mz_uint64 offset,
                                const void *data, size_t size)
{
    SocketOutput *output = (SocketOutput *)opaque;
    offset = offset;
    if (!output->ok || !send_all(output->socket, (const char *)data, size))
    {
        output->ok = false;
        return 0;
    }
    return size;
}

bool ZhappServer::SendFile(SOCKET socket, const char *name,
                            const char *method)
{
    mz_zip_archive_file_stat stat;
    char header[512];
    int length;
    SocketOutput output;

    if (!archive_.FindFile(name, false, &stat))
        return SendError(socket, 404, "Not Found", "Not found\n");
    length = _snprintf(header, sizeof(header) - 1,
                       "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                       "Content-Length: %I64u\r\nConnection: close\r\n\r\n",
                       mime_type(name), stat.m_uncomp_size);
    if (length < 0 || !send_all(socket, header, (size_t)length))
        return false;
    if (ascii_equal_ci(method, "HEAD"))
        return true;
    output.socket = socket;
    output.ok = true;
    if (!archive_.Extract(name, SendZipData, &output, &stat))
        return false;
    return output.ok;
}

bool ZhappServer::SendSingleFile(SOCKET socket, const char *method)
{
    HANDLE file;
    LARGE_INTEGER fileSize;
    char pathUtf8[MAX_PATH * 16];
    char header[512];
    char buffer[64 * 1024];
    ULONGLONG remaining;
    int length;

    file = CreateFileW(archivePath_, GENERIC_READ, FILE_SHARE_READ,
                       0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
        return SendError(socket, 404, "Not Found", "Not found\n");
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 0 ||
        !wide_to_utf8_text(archivePath_, pathUtf8, sizeof(pathUtf8)))
    {
        CloseHandle(file);
        return SendError(socket, 500, "Internal Server Error",
                         "Could not read file\n");
    }
    length = _snprintf(header, sizeof(header) - 1,
                       "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n"
                       "Content-Length: %I64u\r\nConnection: close\r\n\r\n",
                       mime_type(pathUtf8),
                       (unsigned __int64)fileSize.QuadPart);
    if (length < 0 || !send_all(socket, header, (size_t)length))
    {
        CloseHandle(file);
        return false;
    }
    if (ascii_equal_ci(method, "HEAD"))
    {
        CloseHandle(file);
        return true;
    }

    remaining = (ULONGLONG)fileSize.QuadPart;
    while (remaining)
    {
        DWORD requested = (DWORD)(remaining > sizeof(buffer) ?
                                   sizeof(buffer) : remaining);
        DWORD read = 0;
        if (!ReadFile(file, buffer, requested, &read, 0) || !read ||
            !send_all(socket, buffer, read))
        {
            CloseHandle(file);
            return false;
        }
        remaining -= read;
    }
    CloseHandle(file);
    return true;
}

bool ZhappServer::SendDirectory(SOCKET socket, const char *directory,
                                const char *method)
{
    char indexName[260];
    ByteBuffer html;
    char header[512];
    int length;

    if (archive_.FindIndex(directory, indexName, sizeof(indexName)))
        return SendFile(socket, indexName, method);
    if (!archive_.IsDirectory(directory))
        return SendError(socket, 404, "Not Found", "Not found\n");
    if (!archive_.BuildListing(directory, &html))
        return SendError(socket, 500, "Internal Server Error", "Listing failed\n");
    length = _snprintf(header, sizeof(header) - 1,
                       "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                       "Content-Length: %u\r\nConnection: close\r\n\r\n",
                       (unsigned)html.Size());
    if (length < 0 || !send_all(socket, header, (size_t)length))
        return false;
    if (ascii_equal_ci(method, "HEAD"))
        return true;
    return send_all(socket, html.Data(), html.Size());
}

void ZhappServer::HandleRequest(SOCKET socket, const char *request,
                                size_t length)
{
    char method[16];
    char target[1024];
    NormalizedPath path;
    char fullName[520];
    mz_zip_archive_file_stat stat;
    size_t rootLength;
    size_t pathLength;

    length = length;
    if (!parse_request_line(request, method, sizeof(method), target,
                            sizeof(target)))
    {
        SendError(socket, 400, "Bad Request", "Malformed request\n");
        return;
    }
    if (!ascii_equal_ci(method, "GET") && !ascii_equal_ci(method, "HEAD"))
    {
        SendError(socket, 405, "Method Not Allowed", "GET and HEAD only\n");
        return;
    }
    if (ascii_equal_ci(target, "/__zhapp/runtime.js"))
    {
        SendRuntime(socket, method);
        return;
    }
    if (ascii_equal_ci(target, "/__zhapp/restart-command"))
    {
        char authorization[512];
        if (!fsGateway_ || !request_authorization(request, authorization,
                                                   sizeof(authorization)) ||
            !ascii_starts_ci(authorization, "Bearer ") ||
            !constant_time_equal_text(authorization + 7,
                                       fsGateway_->Token()))
        {
            SendError(socket, 401, "Unauthorized", "A valid bearer token is required\n");
            return;
        }
        if (!ascii_equal_ci(method, "GET"))
        {
            SendError(socket, 405, "Method Not Allowed", "GET only\n");
            return;
        }
        SendRestartCommand(socket);
        return;
    }
    if (ascii_equal_ci(target, "/__zhapp/ping"))
    {
        SendKeepAlive(socket);
        return;
    }
    if (!normalize_url_path(target, &path))
    {
        SendError(socket, 403, "Forbidden", "Invalid archive path\n");
        return;
    }
    if (singleFile_)
    {
        if (!path.value[0])
            SendSingleFile(socket, method);
        else
            SendError(socket, 404, "Not Found", "Not found\n");
        return;
    }
    rootLength = strlen(archive_.RootPrefix());
    pathLength = strlen(path.value);
    if (rootLength + pathLength + 2 >= sizeof(fullName))
    {
        SendError(socket, 414, "URI Too Long", "Path too long\n");
        return;
    }
    strcpy(fullName, archive_.RootPrefix());
    strcat(fullName, path.value);
    if (path.trailingSlash && fullName[0] &&
        fullName[strlen(fullName) - 1] != '/')
        strcat(fullName, "/");

    if (!path.value[0] || path.trailingSlash)
    {
        SendDirectory(socket, fullName, method);
        return;
    }
    if (archive_.FindFile(fullName, false, &stat))
    {
        SendFile(socket, fullName, method);
        return;
    }
    if (archive_.IsDirectory(fullName))
    {
        char location[600];
        strcpy(location, target);
        if (!strchr(location, '?') && !strchr(location, '#'))
            strcat(location, "/");
        SendRedirect(socket, location);
        return;
    }
    SendError(socket, 404, "Not Found", "Not found\n");
}

struct AppState;
static void remove_tray_icon(AppState *app);

struct AppState
{
    HWND window;
    HINSTANCE instance;
    ZhappServer server;
    ZhappFsGateway fsGateway;
    Options options;
    bool keepAlive;
    bool trayAdded;
    bool shutdownStarted;
    ShutdownReason pendingShutdownReason;
    NOTIFYICONDATAW icon;
    unsigned long startupPermissionAccess;
    unsigned long startupPermissionScope;
    bool hasStartupPermissionManifest;

    ~AppState()
    {
        /* The message/window paths normally remove the icon first.  Keep an
           object-lifetime fallback as well so a future early return or C++
           exception cannot destroy the AppState while leaving Explorer with
           a live notification entry.  This cannot run after TerminateProcess
           or a hard crash, but it closes every normal C++ lifetime path. */
        remove_tray_icon(this);
    }

    AppState() : window(0), instance(0), keepAlive(false), trayAdded(false),
                 shutdownStarted(false), pendingShutdownReason(SHUTDOWN_REASON_NONE),
                 startupPermissionAccess(0), startupPermissionScope(0),
                 hasStartupPermissionManifest(false)
    {
        ZeroMemory(&icon, sizeof(icon));
    }
};

static AppState *g_app = 0;

enum
{
    ID_PERMISSION_REQUEST_PATH = 2001,
    ID_PERMISSION_READ = 2002,
    ID_PERMISSION_WRITE = 2003,
    ID_PERMISSION_FOLDER = 2004,
    ID_PERMISSION_FOLDER_PATH = 2005,
    ID_PERMISSION_BROWSE = 2006,
    ID_PERMISSION_ALL_DRIVES = 2007
};

struct PermissionDialogContext
{
    unsigned long requestedAccess;
    unsigned long requestedScope;
    std::wstring applicationName;
    std::wstring requestedPath;
    std::wstring folder;
    std::string folderUtf8;
    unsigned long selectedAccess;
    unsigned long selectedScope;
    bool accepted;

    PermissionDialogContext() : requestedAccess(0), requestedScope(0),
                                selectedAccess(0),
                                selectedScope(0), accepted(false) {}
};

struct PermissionPrompt
{
    AppState *app;
    PermissionDialogContext dialog;
    ZhappFsGateway::PermissionGrant *grant;
    bool result;

    PermissionPrompt() : app(0), grant(0), result(false) {}
};

static bool permission_parent_path(const std::wstring &path,
                                   std::wstring *parent)
{
    size_t slash = path.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        return false;
    if (slash == 2 && path.size() > 1 && path[1] == L':')
        parent->assign(path.c_str(), 3);
    else if (slash == 0)
        parent->assign(path.c_str(), 1);
    else
        parent->assign(path.c_str(), slash);
    return !parent->empty();
}

static LPCWSTR file_name_only(LPCWSTR path);

static bool permission_default_folder(const std::wstring &path,
                                      std::wstring *folder)
{
    DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY))
    {
        *folder = path;
        return true;
    }
    return permission_parent_path(path, folder);
}

static bool permission_fixed_local_path(const std::wstring &path)
{
    wchar_t volume[32768];
    if (!GetVolumePathNameW(path.c_str(), volume,
                            sizeof(volume) / sizeof(volume[0])))
        return false;
    if (volume[0] == L'\\' && volume[1] == L'\\')
        return false;
    return GetDriveTypeW(volume) == DRIVE_FIXED;
}

static BYTE *permission_dialog_word(BYTE *cursor, WORD value)
{
    CopyMemory(cursor, &value, sizeof(value));
    return cursor + sizeof(value);
}

static BYTE *permission_dialog_string(BYTE *cursor, LPCWSTR value)
{
    size_t length = wcslen(value) + 1;
    CopyMemory(cursor, value, length * sizeof(wchar_t));
    return cursor + length * sizeof(wchar_t);
}

static BYTE *permission_dialog_align(BYTE *cursor)
{
    ULONG_PTR value = (ULONG_PTR)cursor;
    value = (value + 3) & ~(ULONG_PTR)3;
    return (BYTE *)value;
}

static BYTE *permission_dialog_item(BYTE *cursor, DWORD style, short x,
                                    short y, short width, short height,
                                    WORD id, WORD classAtom,
                                    LPCWSTR title)
{
    DLGITEMTEMPLATE *item;
    cursor = permission_dialog_align(cursor);
    item = (DLGITEMTEMPLATE *)cursor;
    item->style = style;
    item->dwExtendedStyle = 0;
    item->x = x;
    item->y = y;
    item->cx = width;
    item->cy = height;
    item->id = id;
    cursor += sizeof(*item);
    cursor = permission_dialog_word(cursor, 0xFFFF);
    cursor = permission_dialog_word(cursor, classAtom);
    cursor = permission_dialog_string(cursor, title ? title : L"");
    return permission_dialog_word(cursor, 0);
}

static BYTE *permission_dialog_template(BYTE *buffer)
{
    DLGTEMPLATE *dialog = (DLGTEMPLATE *)buffer;
    BYTE *cursor = buffer + sizeof(*dialog);

    ZeroMemory(dialog, sizeof(*dialog));
    dialog->style = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU |
                    DS_SETFONT;
    dialog->cdit = 11;
    dialog->x = 10;
    dialog->y = 10;
    dialog->cx = 360;
    dialog->cy = 220;
    cursor = permission_dialog_word(cursor, 0);
    cursor = permission_dialog_word(cursor, 0);
    cursor = permission_dialog_string(cursor, L"File access requested");
    cursor = permission_dialog_word(cursor, 9);
    cursor = permission_dialog_string(cursor, L"MS Shell Dlg");

    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE,
                                    8, 8, 344, 18, (WORD)-1, 0x0082,
                                    L"This application is requesting filesystem access:");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    ES_AUTOHSCROLL | ES_READONLY | WS_BORDER,
                                    8, 29, 344, 18,
                                    ID_PERMISSION_REQUEST_PATH, 0x0081, L"");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    BS_AUTOCHECKBOX | WS_TABSTOP,
                                    8, 54, 155, 16, ID_PERMISSION_READ,
                                    0x0080, L"Read files and folders");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    BS_AUTOCHECKBOX | WS_TABSTOP,
                                    176, 54, 170, 16, ID_PERMISSION_WRITE,
                                    0x0080, L"Modify files and folders");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE,
                                    8, 78, 100, 16, (WORD)-1, 0x0082,
                                    L"Scope:");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_GROUP | BS_AUTORADIOBUTTON | WS_TABSTOP,
                                    8, 96, 190, 16, ID_PERMISSION_FOLDER,
                                    0x0080, L"Requested folder and children");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    ES_AUTOHSCROLL | ES_READONLY | WS_BORDER,
                                    8, 115, 270, 18,
                                    ID_PERMISSION_FOLDER_PATH, 0x0081, L"");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_TABSTOP | BS_PUSHBUTTON,
                                    286, 115, 66, 18, ID_PERMISSION_BROWSE,
                                    0x0080, L"Browse...");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    BS_AUTORADIOBUTTON | WS_TABSTOP,
                                    8, 140, 250, 16, ID_PERMISSION_ALL_DRIVES,
                                    0x0080, L"All local fixed drives");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_TABSTOP | BS_DEFPUSHBUTTON,
                                    208, 178, 68, 20, IDOK, 0x0080, L"Allow");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_TABSTOP | BS_PUSHBUTTON,
                                    284, 178, 68, 20, IDCANCEL, 0x0080, L"Deny");
    return cursor;
}

static int CALLBACK permission_browse_callback(HWND window, UINT message,
                                               LPARAM, LPARAM data)
{
    if (message == BFFM_INITIALIZED)
        SendMessageW(window, BFFM_SETSELECTIONW, TRUE, data);
    return 0;
}

static bool permission_choose_folder(HWND owner, std::wstring *folder)
{
    BROWSEINFOW browse;
    wchar_t displayName[32768];
    PIDLIST_ABSOLUTE item;
    ZeroMemory(&browse, sizeof(browse));
    ZeroMemory(displayName, sizeof(displayName));
    browse.hwndOwner = owner;
    browse.pszDisplayName = displayName;
    browse.lpszTitle = L"Choose the folder this application may access";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    browse.lpfn = permission_browse_callback;
    browse.lParam = (LPARAM)folder->c_str();
    item = SHBrowseForFolderW(&browse);
    if (!item)
        return false;
    if (!SHGetPathFromIDListW(item, displayName))
    {
        CoTaskMemFree(item);
        return false;
    }
    folder->assign(displayName, wcslen(displayName));
    CoTaskMemFree(item);
    return true;
}

static INT_PTR CALLBACK permission_dialog_proc(HWND window, UINT message,
                                               WPARAM wParam, LPARAM lParam)
{
    PermissionDialogContext *context =
        (PermissionDialogContext *)GetWindowLongPtrW(window, DWLP_USER);
    if (message == WM_INITDIALOG)
    {
        context = (PermissionDialogContext *)lParam;
        SetWindowLongPtrW(window, DWLP_USER, (LONG_PTR)context);
        /* The request normally originates in a worker thread while the
           browser owns the foreground.  Make the prompt visible first, then
           ask Windows to activate it; the top-level dialog remains modal and
           is not left topmost after it is closed. */
        SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(window);
        BringWindowToTop(window);
        SetActiveWindow(window);
        if (GetForegroundWindow() != window)
        {
            FLASHWINFO flash;
            ZeroMemory(&flash, sizeof(flash));
            flash.cbSize = sizeof(flash);
            flash.hwnd = window;
            flash.dwFlags = FLASHW_CAPTION | FLASHW_TRAY;
            flash.uCount = 3;
            flash.dwTimeout = 0;
            FlashWindowEx(&flash);
        }
        SetWindowTextW(window, context->applicationName.c_str());
        SetDlgItemTextW(window, ID_PERMISSION_REQUEST_PATH,
                        context->requestedPath.c_str());
        SetDlgItemTextW(window, ID_PERMISSION_FOLDER_PATH,
                        context->folder.c_str());
        SendDlgItemMessageW(window, ID_PERMISSION_FOLDER, BM_SETCHECK,
                            context->requestedScope == ZhappFsGateway::PermissionAllFixedLocalDrives ?
                                BST_UNCHECKED : BST_CHECKED, 0);
        SendDlgItemMessageW(window, ID_PERMISSION_ALL_DRIVES, BM_SETCHECK,
                            context->requestedScope == ZhappFsGateway::PermissionAllFixedLocalDrives ?
                                BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(GetDlgItem(window, ID_PERMISSION_ALL_DRIVES),
                     permission_fixed_local_path(context->requestedPath) &&
                     context->requestedScope != ZhappFsGateway::PermissionFolder);
        EnableWindow(GetDlgItem(window, ID_PERMISSION_FOLDER),
                     context->requestedScope != ZhappFsGateway::PermissionAllFixedLocalDrives);
        EnableWindow(GetDlgItem(window, ID_PERMISSION_FOLDER_PATH),
                     context->requestedScope != ZhappFsGateway::PermissionAllFixedLocalDrives);
        EnableWindow(GetDlgItem(window, ID_PERMISSION_BROWSE),
                     context->requestedScope != ZhappFsGateway::PermissionAllFixedLocalDrives);
        SendDlgItemMessageW(window, ID_PERMISSION_READ, BM_SETCHECK,
                            (context->requestedAccess & ZhappFsGateway::PermissionRead) ?
                                BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(window, ID_PERMISSION_WRITE, BM_SETCHECK,
                            (context->requestedAccess & ZhappFsGateway::PermissionWrite) ?
                                BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(GetDlgItem(window, ID_PERMISSION_READ),
                     !(context->requestedAccess & ZhappFsGateway::PermissionRead));
        EnableWindow(GetDlgItem(window, ID_PERMISSION_WRITE),
                     !(context->requestedAccess & ZhappFsGateway::PermissionWrite));
        return TRUE;
    }
    if (!context)
        return FALSE;
    if (message == WM_COMMAND)
    {
        WORD id = LOWORD(wParam);
        if (id == ID_PERMISSION_FOLDER || id == ID_PERMISSION_ALL_DRIVES)
        {
            bool folder = SendDlgItemMessageW(window, ID_PERMISSION_FOLDER,
                                              BM_GETCHECK, 0, 0) == BST_CHECKED;
            EnableWindow(GetDlgItem(window, ID_PERMISSION_FOLDER_PATH), folder);
            EnableWindow(GetDlgItem(window, ID_PERMISSION_BROWSE), folder);
            return TRUE;
        }
        if (id == ID_PERMISSION_BROWSE)
        {
            if (permission_choose_folder(window, &context->folder))
                SetDlgItemTextW(window, ID_PERMISSION_FOLDER_PATH,
                                context->folder.c_str());
            return TRUE;
        }
        if (id == IDOK)
        {
            unsigned long access = 0;
            bool folder = SendDlgItemMessageW(window, ID_PERMISSION_FOLDER,
                                               BM_GETCHECK, 0, 0) == BST_CHECKED;
            if (SendDlgItemMessageW(window, ID_PERMISSION_READ, BM_GETCHECK, 0, 0) == BST_CHECKED)
                access |= ZhappFsGateway::PermissionRead;
            if (SendDlgItemMessageW(window, ID_PERMISSION_WRITE, BM_GETCHECK, 0, 0) == BST_CHECKED)
                access |= ZhappFsGateway::PermissionWrite;
            if ((access & context->requestedAccess) != context->requestedAccess)
            {
                MessageBoxW(window,
                            L"The requested operation needs the selected access.",
                            L"zhapp", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            if (folder && context->folder.empty())
            {
                MessageBoxW(window, L"Choose a folder before allowing access.",
                            L"zhapp", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            if (folder)
            {
                char folderUtf8[32768];
                if (!wide_to_utf8_text(context->folder.c_str(), folderUtf8,
                                       sizeof(folderUtf8)))
                {
                    MessageBoxW(window, L"The selected folder path is too long or invalid.",
                                L"zhapp", MB_OK | MB_ICONWARNING);
                    return TRUE;
                }
                context->folderUtf8 = folderUtf8;
            }
            context->selectedAccess = access;
            context->selectedScope = folder ? ZhappFsGateway::PermissionFolder :
                                              ZhappFsGateway::PermissionAllFixedLocalDrives;
            context->accepted = true;
            EndDialog(window, IDOK);
            return TRUE;
        }
        if (id == IDCANCEL)
        {
            EndDialog(window, IDCANCEL);
            return TRUE;
        }
    }
    return FALSE;
}

static bool run_permission_dialog(PermissionPrompt *prompt)
{
    BYTE templateData[8192];
    INT_PTR result;
    HWND foreground;
    DWORD foregroundThread;
    DWORD currentThread;
    bool attached;

    if (!prompt || !prompt->app || !prompt->grant)
        return false;
    foreground = GetForegroundWindow();
    currentThread = GetCurrentThreadId();
    foregroundThread = foreground ? GetWindowThreadProcessId(foreground, 0) : 0;
    attached = foregroundThread && foregroundThread != currentThread &&
               AttachThreadInput(currentThread, foregroundThread, TRUE) != FALSE;
    permission_dialog_template(templateData);
    result = DialogBoxIndirectParamW(prompt->app->instance,
                                     (DLGTEMPLATE *)templateData,
                                     prompt->app->window,
                                     permission_dialog_proc,
                                     (LPARAM)&prompt->dialog);
    if (attached)
        AttachThreadInput(currentThread, foregroundThread, FALSE);
    if (result != IDOK || !prompt->dialog.accepted)
        return false;
    prompt->grant->access = prompt->dialog.selectedAccess;
    prompt->grant->scope = prompt->dialog.selectedScope;
    prompt->grant->folderUtf8 =
        prompt->dialog.selectedScope == ZhappFsGateway::PermissionFolder ?
        prompt->dialog.folderUtf8.c_str() : 0;
    return true;
}

static bool show_permission_dialog(void *opaque,
                                   const ZhappFsGateway::PermissionRequest *request,
                                   ZhappFsGateway::PermissionGrant *grant)
{
    AppState *app = (AppState *)opaque;
    PermissionPrompt prompt;
    wchar_t requested[32768];

    if (!app || !request || !grant)
        return false;

    /* The offline functional suite has no interactive desktop.  This hook is
       intentionally environment-only and is not part of the user-facing
       permission flow. */
    if (getenv("ZHAPP_TEST_AUTO_GRANT") &&
        strcmp(getenv("ZHAPP_TEST_AUTO_GRANT"), "1") == 0)
    {
        grant->access = request->access;
        grant->scope = request->scope ? request->scope :
                       ZhappFsGateway::PermissionAllFixedLocalDrives;
        grant->folderUtf8 = grant->scope == ZhappFsGateway::PermissionFolder ?
                            request->pathUtf8 : 0;
        return true;
    }
    if (!request->pathUtf8 ||
        !utf8_to_wide_text(request->pathUtf8, requested,
                           sizeof(requested) / sizeof(requested[0])) ||
        !permission_default_folder(requested, &prompt.dialog.folder) ||
        !app->window)
        return false;
    prompt.app = app;
    prompt.grant = grant;
    prompt.dialog.requestedAccess = request->access;
    prompt.dialog.requestedScope = request->scope;
    prompt.dialog.applicationName.assign(L"File access requested - ",
                                         wcslen(L"File access requested - "));
    prompt.dialog.applicationName.append(file_name_only(app->server.ArchivePath()));
    prompt.dialog.requestedPath.assign(requested, wcslen(requested));

    /* DialogBoxIndirectParamW must run on the thread that owns the hidden
       tray window.  Sending the message synchronously preserves the callback
       contract while letting the UI thread run the modal message loop and
       own foreground activation. */
    SendMessageW(app->window, WM_ZHAPP_PERMISSION, 0, (LPARAM)&prompt);
    return prompt.result;
}

static LPCWSTR file_name_only(LPCWSTR path)
{
    LPCWSTR slash = wcsrchr(path, L'\\');
    LPCWSTR forward = wcsrchr(path, L'/');
    if (forward && (!slash || forward > slash))
        slash = forward;
    return slash ? slash + 1 : path;
}

static bool choose_content(HWND owner, wchar_t *path, DWORD capacity)
{
    OPENFILENAMEW dialog;
    ZeroMemory(&dialog, sizeof(dialog));
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"zhapp content (*.zhapp;*.zip;*.html;*.htm)\0*.zhapp;*.zip;*.html;*.htm\0All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = capacity;
    dialog.lpstrTitle = L"Open zhapp content";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    return GetOpenFileNameW(&dialog) != FALSE;
}

static bool parse_unsigned(const wchar_t *value, DWORD *result)
{
    unsigned long number = 0;
    if (!value || !*value)
        return false;
    while (*value)
    {
        if (*value < L'0' || *value > L'9')
            return false;
        number = number * 10 + (unsigned long)(*value - L'0');
        if (number > 0xFFFFFFFFUL)
            return false;
        ++value;
    }
    *result = (DWORD)number;
    return true;
}

static bool parse_port(const wchar_t *value, int *result)
{
    DWORD number;
    if (!parse_unsigned(value, &number) || number > 65535)
        return false;
    *result = (int)number;
    return true;
}

static bool copy_wide(wchar_t *destination, size_t capacity,
                      LPCWSTR source)
{
    size_t length = wcslen(source);
    if (length >= capacity)
        return false;
    CopyMemory(destination, source, (length + 1) * sizeof(wchar_t));
    return true;
}

static bool copy_resume_token(char *destination, size_t capacity,
                              LPCWSTR source)
{
    size_t length;
    size_t i;

    if (!destination || !source)
        return false;
    length = wcslen(source);
    if (length != 22 || length >= capacity)
        return false;
    for (i = 0; i < length; ++i)
    {
        wchar_t ch = source[i];
        if (!((ch >= L'A' && ch <= L'Z') ||
              (ch >= L'a' && ch <= L'z') ||
              (ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L'_'))
            return false;
        destination[i] = (char)ch;
    }
    destination[length] = 0;
    return true;
}

static bool build_gateway_identity(const ZhappServer *server,
                                   ZhappFsGateway::ApplicationIdentity *identity,
                                   ByteBuffer *storage,
                                   const ByteBuffer *permissionManifest,
                                   bool permissionManifestPresent)
{
    wchar_t fullPath[MAX_PATH * 4];
    wchar_t longPath[MAX_PATH * 4];
    char utf8Path[MAX_PATH * 8];
    DWORD length;

    if (!server || !identity || !storage)
        return false;
    *identity = ZhappFsGateway::ApplicationIdentity();
    storage->Clear();
    identity->manifestVersion = 2;
    if (!server->IsSingleFile())
    {
        if (!server->BuildZipCrcManifest(storage))
            return false;
    }
    else
    {
        length = GetFullPathNameW(server->ArchivePath(),
                                  sizeof(fullPath) / sizeof(fullPath[0]),
                                  fullPath, 0);
        if (!length || length >= sizeof(fullPath) / sizeof(fullPath[0]))
            return false;
        if (GetLongPathNameW(fullPath, longPath,
                             sizeof(longPath) / sizeof(longPath[0])) != 0)
        {
            CopyMemory(fullPath, longPath,
                       (wcslen(longPath) + 1) * sizeof(wchar_t));
        }
        CharUpperBuffW(fullPath, (DWORD)wcslen(fullPath));
        if (!wide_to_utf8_text(fullPath, utf8Path, sizeof(utf8Path)))
            return false;
        if (!storage->AppendText("ZHAPP-BARE-HTML-PATH-1") ||
            !storage->Append(utf8Path, strlen(utf8Path)))
            return false;
    }
    if (!storage->AppendText("ZHAPP-PERMISSIONS-MANIFEST-1"))
        return false;
    if (!storage->Append(permissionManifestPresent ? "\x01" : "\x00", 1))
        return false;
    {
        unsigned char lengthBytes[4];
        size_t length = permissionManifest ? permissionManifest->Size() : 0;
        if (length > 0xFFFFFFFFUL)
            return false;
        lengthBytes[0] = (unsigned char)(length & 0xFF);
        lengthBytes[1] = (unsigned char)((length >> 8) & 0xFF);
        lengthBytes[2] = (unsigned char)((length >> 16) & 0xFF);
        lengthBytes[3] = (unsigned char)((length >> 24) & 0xFF);
        if (!storage->Append(lengthBytes, sizeof(lengthBytes)) ||
            (length && (!permissionManifest ||
                        !storage->Append(permissionManifest->Data(), length))))
            return false;
    }
    identity->zipCrcManifest = (const unsigned char *)storage->Data();
    identity->zipCrcManifestSize = storage->Size();
    return identity->zipCrcManifestSize != 0;
}

static bool parse_options(Options *options)
{
    int count;
    int i;
    LPWSTR *arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments)
        return false;

    for (i = 1; i < count; ++i)
    {
        LPCWSTR argument = arguments[i];
        if (wcscmp(argument, L"--no-browser") == 0)
        {
            options->noBrowser = true;
        }
        else if (wcscmp(argument, L"--fs-gateway") == 0)
        {
            options->fsGateway = true;
        }
        else if (wcscmp(argument, L"--port") == 0 && i + 1 < count)
        {
            if (!parse_port(arguments[++i], &options->port))
            {
                LocalFree(arguments);
                return false;
            }
        }
        else if (wcscmp(argument, L"--idle-timeout") == 0 && i + 1 < count)
        {
            if (!parse_unsigned(arguments[++i], &options->idleSeconds) ||
                options->idleSeconds == 0)
            {
                LocalFree(arguments);
                return false;
            }
        }
        else if (wcscmp(argument, L"--resume-token") == 0 && i + 1 < count)
        {
            if (!copy_resume_token(options->resumeToken,
                                   sizeof(options->resumeToken),
                                   arguments[++i]))
            {
                LocalFree(arguments);
                return false;
            }
            options->hasResumeToken = true;
        }
        else if (wcscmp(argument, L"--ready-file") == 0 && i + 1 < count)
        {
            if (!copy_wide(options->readyFile,
                           sizeof(options->readyFile) / sizeof(options->readyFile[0]),
                           arguments[++i]))
            {
                LocalFree(arguments);
                return false;
            }
            options->hasReadyFile = true;
        }
        else if (argument[0] == L'-')
        {
            LocalFree(arguments);
            return false;
        }
        else if (!options->hasContent &&
                 copy_wide(options->contentPath,
                            sizeof(options->contentPath) / sizeof(options->contentPath[0]),
                            argument))
        {
            options->hasContent = true;
        }
        else
        {
            LocalFree(arguments);
            return false;
        }
    }
    LocalFree(arguments);
    return true;
}

static bool copy_clipboard_text(HWND owner, LPCWSTR text)
{
    HGLOBAL memory;
    wchar_t *destination;
    SIZE_T bytes = (wcslen(text) + 1) * sizeof(wchar_t);

    if (!OpenClipboard(owner))
        return false;
    EmptyClipboard();
    memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!memory)
    {
        CloseClipboard();
        return false;
    }
    destination = (wchar_t *)GlobalLock(memory);
    if (!destination)
    {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    CopyMemory(destination, text, bytes);
    GlobalUnlock(memory);
    if (!SetClipboardData(CF_UNICODETEXT, memory))
    {
        GlobalFree(memory);
        CloseClipboard();
        return false;
    }
    CloseClipboard();
    return true;
}

static bool copy_clipboard_utf8(HWND owner, const char *text)
{
    wchar_t wide[512];
    if (!utf8_to_wide_text(text, wide, sizeof(wide) / sizeof(wide[0])))
        return false;
    return copy_clipboard_text(owner, wide);
}

static void show_info(AppState *app)
{
    wchar_t text[2048];
    wchar_t root[512];
    wchar_t index[512];
    if (app->server.IsSingleFile())
    {
        _snwprintf(text, sizeof(text) / sizeof(text[0]) - 1,
                   L"HTML file: %s\nURL: %S\nIdle timeout: %lu minutes",
                   file_name_only(app->server.ArchivePath()), app->server.Url(),
                   (unsigned long)(app->options.idleSeconds / 60));
        text[sizeof(text) / sizeof(text[0]) - 1] = 0;
        MessageBoxW(app->window, text, L"zhapp", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (!utf8_to_wide_text(app->server.ArchiveRoot(), root,
                           sizeof(root) / sizeof(root[0])))
        wcscpy(root, L"(archive root)");
    if (!utf8_to_wide_text(app->server.ArchiveIndex(), index,
                           sizeof(index) / sizeof(index[0])))
        wcscpy(index, L"(none)");
    _snwprintf(text, sizeof(text) / sizeof(text[0]) - 1,
               L"Archive: %s\nURL: %S\nRoot inside archive: %s\n"
               L"Selected index: %s\nIdle timeout: %lu minutes",
               file_name_only(app->server.ArchivePath()), app->server.Url(),
               root[0] ? root : L"(archive root)",
               index[0] ? index : L"(directory listings)",
               (unsigned long)(app->options.idleSeconds / 60));
    text[sizeof(text) / sizeof(text[0]) - 1] = 0;
    MessageBoxW(app->window, text, L"zhapp", MB_OK | MB_ICONINFORMATION);
}

static bool build_launch_url(AppState *app, char *buffer, size_t capacity);

static void open_browser(AppState *app)
{
    char url[256];
    if (build_launch_url(app, url, sizeof(url)))
        ShellExecuteA(app->window, "open", url, 0, 0, SW_SHOWNORMAL);
}

static bool build_launch_url(AppState *app, char *buffer, size_t capacity)
{
    char timeoutText[32];
    const char *fragment = app->options.fsGateway ?
                           app->fsGateway.UrlFragment() : "";
    int timeoutLength = _snprintf(timeoutText, sizeof(timeoutText) - 1,
                                  "%lu", (unsigned long)app->options.idleSeconds);
    size_t needed = strlen(app->server.Url());
    if (timeoutLength < 0)
        return false;
    timeoutText[sizeof(timeoutText) - 1] = 0;
    if (fragment[0])
        needed += strlen(fragment) + strlen("&zhapp_idle_timeout=") +
                  strlen(timeoutText);
    else
        needed += strlen("#zhapp_idle_timeout=") + strlen(timeoutText);
    if (needed + 1 > capacity)
        return false;
    strcpy(buffer, app->server.Url());
    if (fragment[0])
    {
        strcat(buffer, fragment);
        strcat(buffer, "&zhapp_idle_timeout=");
    }
    else
        strcat(buffer, "#zhapp_idle_timeout=");
    strcat(buffer, timeoutText);
    return true;
}

static void show_tray_menu(AppState *app)
{
    HMENU menu = CreatePopupMenu();
    POINT point;
    if (!menu)
        return;
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"Open in browser");
    AppendMenuW(menu, MF_STRING, ID_TRAY_COPY, L"Copy URL");
    AppendMenuW(menu, MF_STRING, ID_TRAY_INFO, L"Show content information");
    if (app->options.fsGateway)
        AppendMenuW(menu, MF_STRING, ID_TRAY_REVOKE_PERMISSIONS,
                    L"Revoke file permissions");
    AppendMenuW(menu, MF_SEPARATOR, 0, 0);
    AppendMenuW(menu, MF_STRING | (app->keepAlive ? MF_CHECKED : 0),
                ID_TRAY_KEEP_ALIVE, L"Keep alive");
    AppendMenuW(menu, MF_STRING, ID_TRAY_STOP, L"Stop server");
    AppendMenuW(menu, MF_STRING, ID_TRAY_EXIT, L"Exit");
    GetCursorPos(&point);
    SetForegroundWindow(app->window);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, point.x, point.y, 0,
                   app->window, 0);
    PostMessageW(app->window, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

static void remove_tray_icon(AppState *app)
{
    if (app->trayAdded)
    {
        Shell_NotifyIconW(NIM_DELETE, &app->icon);
    }
    app->trayAdded = false;
    ZeroMemory(&app->icon, sizeof(app->icon));
}

static bool add_tray_icon(AppState *app)
{
    ZeroMemory(&app->icon, sizeof(app->icon));
    app->icon.cbSize = sizeof(app->icon);
    app->icon.hWnd = app->window;
    app->icon.uID = 1;
    app->icon.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    app->icon.uCallbackMessage = WM_ZHAPP_TRAY;
    app->icon.hIcon = LoadIconW(app->instance, MAKEINTRESOURCEW(IDI_ZHAPP));
    if (!app->icon.hIcon)
        app->icon.hIcon = LoadIconW(0, MAKEINTRESOURCEW(IDI_APPLICATION));
    wcsncpy(app->icon.szTip, file_name_only(app->server.ArchivePath()),
            sizeof(app->icon.szTip) / sizeof(app->icon.szTip[0]) - 1);
    app->icon.szTip[sizeof(app->icon.szTip) / sizeof(app->icon.szTip[0]) - 1] = 0;
    if (Shell_NotifyIconW(NIM_ADD, &app->icon) == FALSE)
    {
        ZeroMemory(&app->icon, sizeof(app->icon));
        return false;
    }
    app->trayAdded = true;
    return true;
}

static const char *shutdown_reason_name(ShutdownReason reason)
{
    switch (reason)
    {
    case SHUTDOWN_REASON_IDLE_TIMEOUT: return "idle-timeout";
    case SHUTDOWN_REASON_TRAY_STOP: return "tray-stop";
    case SHUTDOWN_REASON_TRAY_EXIT: return "tray-exit";
    case SHUTDOWN_REASON_WINDOW_CLOSE: return "window-close";
    case SHUTDOWN_REASON_MESSAGE_QUIT: return "message-quit";
    case SHUTDOWN_REASON_MESSAGE_ERROR: return "message-loop-error";
    case SHUTDOWN_REASON_SYSTEM_SHUTDOWN: return "system-shutdown";
    case SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE:
        return "startup-gateway-failure";
    case SHUTDOWN_REASON_STARTUP_WINDOW_FAILURE:
        return "startup-window-failure";
    default: return "unknown";
    }
}

static bool build_adjacent_path(LPCWSTR executablePath, LPCWSTR fileName,
                                wchar_t *buffer, size_t capacity)
{
    const wchar_t *slash;
    const wchar_t *otherSlash;
    size_t directoryLength;
    size_t fileLength;

    if (!executablePath || !executablePath[0] || !fileName || !fileName[0] ||
        !buffer || capacity < 2)
        return false;
    slash = wcsrchr(executablePath, L'\\');
    otherSlash = wcsrchr(executablePath, L'/');
    if (!slash || (otherSlash && otherSlash > slash))
        slash = otherSlash;
    if (!slash)
        return false;
    directoryLength = (size_t)(slash - executablePath) + 1;
    fileLength = wcslen(fileName);
    if (directoryLength + fileLength + 1 > capacity)
        return false;
    CopyMemory(buffer, executablePath, directoryLength * sizeof(wchar_t));
    CopyMemory(buffer + directoryLength, fileName,
               (fileLength + 1) * sizeof(wchar_t));
    return true;
}

static bool append_lifecycle_record(AppState *app, const char *event,
                                    int port, const char *token,
                                    const char *reason)
{
    wchar_t path[MAX_PATH * 4];
    SYSTEMTIME now;
    char line[512];
    HANDLE file;
    DWORD written;
    int length;

    if (!app || !event || !token || !reason ||
        !build_adjacent_path(app->server.ExecutablePath(),
                             SHUTDOWN_LOG_NAME, path,
                             sizeof(path) / sizeof(path[0])))
        return false;
    GetLocalTime(&now);
    length = _snprintf(line, sizeof(line) - 1,
                       "event=%s timestamp=%04u-%02u-%02uT%02u:%02u:%02u.%03u "
                       "port=%d bearer_token=%s reason=%s\r\n",
                       event, (unsigned int)now.wYear, (unsigned int)now.wMonth,
                       (unsigned int)now.wDay, (unsigned int)now.wHour,
                       (unsigned int)now.wMinute, (unsigned int)now.wSecond,
                       (unsigned int)now.wMilliseconds, port,
                       token[0] ? token : "-", reason[0] ? reason : "-");
    if (length < 0 || (size_t)length >= sizeof(line) - 1)
        return false;
    line[length] = 0;
    file = CreateFileW(path, FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    written = 0;
    if (!WriteFile(file, line, (DWORD)length, &written, 0) ||
        written != (DWORD)length)
    {
        CloseHandle(file);
        return false;
    }
    CloseHandle(file);
    return true;
}

static void shutdown_app(AppState *app, ShutdownReason reason)
{
    int port;
    const char *token;

    if (!app || app->shutdownStarted)
        return;
    app->shutdownStarted = true;
    port = app->server.Port();
    token = app->fsGateway.Token();
    append_lifecycle_record(app, "SHUTDOWN", port, token,
                            shutdown_reason_name(reason));
    if (app->window)
        KillTimer(app->window, ID_TIMER_IDLE);
    remove_tray_icon(app);
    app->server.Stop();
    app->fsGateway.Stop();
    delete_ready_file(app->options.hasReadyFile ? app->options.readyFile : 0);
}

static void post_shutdown(AppState *app, ShutdownReason reason)
{
    if (!app || app->shutdownStarted || !app->window)
        return;
    app->pendingShutdownReason = reason;
    PostMessageW(app->window, WM_CLOSE, 0, 0);
}

static LRESULT CALLBACK zhapp_window_proc(HWND window, UINT message,
                                           WPARAM wParam, LPARAM lParam)
{
    AppState *app = (AppState *)GetWindowLongPtrW(window, GWLP_USERDATA);
    switch (message)
    {
    case WM_NCCREATE:
        SetWindowLongPtrW(window, GWLP_USERDATA,
                          (LONG_PTR)((CREATESTRUCTW *)lParam)->lpCreateParams);
        return TRUE;
    case WM_TIMER:
        if (app && wParam == ID_TIMER_IDLE && !app->keepAlive &&
            app->server.ShouldExpire(active_time_milliseconds()))
            post_shutdown(app, SHUTDOWN_REASON_IDLE_TIMEOUT);
        return 0;
    case WM_POWERBROADCAST:
        if (app && (wParam == PBT_APMRESUMEAUTOMATIC ||
                    wParam == PBT_APMRESUMESUSPEND ||
                    wParam == PBT_APMRESUMECRITICAL))
        {
            app->server.OnResume(active_time_milliseconds());
            append_lifecycle_record(app, "RESUME", app->server.Port(),
                                    app->fsGateway.Token(), "15-minute-grace");
            return TRUE;
        }
        return 0;
    case WM_QUERYENDSESSION:
        return TRUE;
    case WM_ENDSESSION:
        if (app && wParam)
            shutdown_app(app, SHUTDOWN_REASON_SYSTEM_SHUTDOWN);
        return 0;
    case WM_ZHAPP_PERMISSION:
        if (app && lParam)
        {
            PermissionPrompt *prompt = (PermissionPrompt *)lParam;
            prompt->result = run_permission_dialog(prompt);
        }
        return 0;
    case WM_COMMAND:
        if (!app)
            return 0;
        switch (LOWORD(wParam))
        {
        case ID_TRAY_OPEN:
            open_browser(app);
            break;
        case ID_TRAY_COPY:
            {
                char url[256];
                if (!build_launch_url(app, url, sizeof(url)) ||
                    !copy_clipboard_utf8(window, url))
                    MessageBoxW(window, L"Could not copy the URL.", L"zhapp",
                                MB_OK | MB_ICONWARNING);
            }
            break;
        case ID_TRAY_INFO:
            show_info(app);
            break;
        case ID_TRAY_REVOKE_PERMISSIONS:
            if (MessageBoxW(window,
                            L"Revoke all saved file permissions for this application?",
                            L"zhapp", MB_YESNO | MB_ICONWARNING) == IDYES)
            {
                app->fsGateway.RevokePermissions();
            }
            break;
        case ID_TRAY_KEEP_ALIVE:
            app->keepAlive = !app->keepAlive;
            break;
        case ID_TRAY_STOP:
            post_shutdown(app, SHUTDOWN_REASON_TRAY_STOP);
            break;
        case ID_TRAY_EXIT:
            post_shutdown(app, SHUTDOWN_REASON_TRAY_EXIT);
            break;
        }
        return 0;
    case WM_ZHAPP_TRAY:
        if (app && (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU))
            show_tray_menu(app);
        else if (app && (lParam == WM_LBUTTONUP || lParam == NIN_SELECT))
            show_tray_menu(app);
        else if (app && lParam == WM_LBUTTONDBLCLK)
            open_browser(app);
        return 0;
    case WM_CLOSE:
        if (app)
        {
            ShutdownReason reason = app->pendingShutdownReason !=
                                    SHUTDOWN_REASON_NONE ?
                                    app->pendingShutdownReason :
                                    SHUTDOWN_REASON_WINDOW_CLOSE;
            shutdown_app(app, reason);
        }
        DestroyWindow(window);
        return 0;
    case WM_DESTROY:
        if (app)
        {
            /* Defense in depth for any future DestroyWindow path that does
               not pass through WM_CLOSE first.  remove_tray_icon is
               idempotent, so the ordinary WM_CLOSE path remains safe. */
            remove_tray_icon(app);
            app->window = 0;
        }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

static bool register_window_class(HINSTANCE instance)
{
    WNDCLASSW windowClass;
    ZeroMemory(&windowClass, sizeof(windowClass));
    windowClass.lpfnWndProc = zhapp_window_proc;
    windowClass.hInstance = instance;
    windowClass.lpszClassName = L"zhapp.server.window";
    windowClass.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(IDI_ZHAPP));
    windowClass.hCursor = LoadCursorW(0, MAKEINTRESOURCEW(IDC_ARROW));
    return RegisterClassW(&windowClass) != 0;
}

static bool create_app_window(AppState *app)
{
    app->window = CreateWindowExW(WS_EX_TOOLWINDOW,
                                  L"zhapp.server.window", L"zhapp",
                                  WS_OVERLAPPEDWINDOW, 0, 0, 320, 160,
                                  0, 0, app->instance, app);
    return app->window != 0;
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous,
                   LPSTR commandLine, int showCommand)
{
    MSG message;
    AppState app;
    previous = previous;
    commandLine = commandLine;
    showCommand = showCommand;
    app.instance = instance;
    g_app = &app;

    if (!parse_options(&app.options))
    {
        MessageBoxW(0, L"Usage: zhapp.exe [content.zhapp|content.zip|page.html|page.htm] [options]\n\n"
                     L"Options: --no-browser --port N --ready-file PATH\n"
                    L"         --idle-timeout SECONDS --resume-token TOKEN",
                    L"zhapp", MB_OK | MB_ICONERROR);
        return 2;
    }
    if (!app.options.hasContent &&
        !choose_content(0, app.options.contentPath,
                        sizeof(app.options.contentPath) /
                        sizeof(app.options.contentPath[0])))
        return 0;
    app.options.hasContent = true;

    if (!register_window_class(instance) ||
        !app.server.Start(app.options.contentPath, app.options.port,
                          app.options.idleSeconds))
    {
        MessageBoxW(0, L"The content could not be opened or the local server "
                    L"could not be started.", L"zhapp",
                    MB_OK | MB_ICONERROR);
        return 1;
    }
    if (app.options.fsGateway)
    {
        ByteBuffer identityStorage;
        ByteBuffer permissionManifest;
        ZhappFsGateway::ApplicationIdentity identity;
        PermissionManifest permissionPolicy;
        bool permissionManifestPresent = false;
        app.fsGateway.SetPermissionCallback(show_permission_dialog, &app);
        if (!app.server.ReadEntrypointPermissionManifest(&permissionManifest,
                                                         &permissionManifestPresent) ||
            (permissionManifestPresent &&
             !parse_permission_manifest(permissionManifest, &permissionPolicy)) ||
            !build_gateway_identity(&app.server, &identity, &identityStorage,
                                    &permissionManifest,
                                    permissionManifestPresent) ||
            !app.fsGateway.SetApplicationIdentity(&identity) ||
            !app.fsGateway.Prepare(0, app.options.hasResumeToken ?
                                    app.options.resumeToken : 0))
        {
            shutdown_app(&app, SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE);
            MessageBoxW(0, L"The filesystem gateway could not be prepared.",
                        L"zhapp", MB_OK | MB_ICONERROR);
            return 1;
        }
        app.hasStartupPermissionManifest = permissionManifestPresent;
        app.startupPermissionAccess = permissionPolicy.access;
        app.startupPermissionScope = permissionPolicy.scope;
    }
    app.server.SetFsGateway(app.options.fsGateway ? &app.fsGateway : 0);
    if (!create_app_window(&app))
    {
        shutdown_app(&app, SHUTDOWN_REASON_STARTUP_WINDOW_FAILURE);
        if (app.window)
            DestroyWindow(app.window);
        MessageBoxW(0, L"Could not create the zhapp tray window.", L"zhapp",
                    MB_OK | MB_ICONERROR);
        return 1;
    }
    if (app.hasStartupPermissionManifest && app.startupPermissionAccess)
    {
        std::wstring folder;
        char folderUtf8[MAX_PATH * 8];
        if (!permission_default_folder(app.server.ArchivePath(),
                                       &folder) ||
            !wide_to_utf8_text(folder.c_str(), folderUtf8, sizeof(folderUtf8)) ||
            !app.fsGateway.RequestPermission(folderUtf8,
                                             app.startupPermissionAccess,
                                             app.startupPermissionScope))
        {
            shutdown_app(&app, SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE);
            if (app.window)
                DestroyWindow(app.window);
            MessageBoxW(0, L"The application's declared filesystem permissions "
                           L"were not granted.", L"zhapp",
                        MB_OK | MB_ICONWARNING);
            return 1;
        }
    }
    if (!add_tray_icon(&app))
    {
        shutdown_app(&app, SHUTDOWN_REASON_STARTUP_WINDOW_FAILURE);
        if (app.window)
            DestroyWindow(app.window);
        MessageBoxW(0, L"Could not create the zhapp tray window.", L"zhapp",
                    MB_OK | MB_ICONERROR);
        return 1;
    }
    append_lifecycle_record(&app, "STARTED", app.server.Port(),
                            app.fsGateway.Token(), "started");
    SetTimer(app.window, ID_TIMER_IDLE, 1000, 0);
    {
        char launchUrl[256];
        if (app.options.hasReadyFile &&
            (!build_launch_url(&app, launchUrl, sizeof(launchUrl)) ||
             !write_ready_file(app.options.readyFile, launchUrl)))
        {
            MessageBoxW(app.window, L"Could not write the ready file.", L"zhapp",
                        MB_OK | MB_ICONWARNING);
        }
    }
    if (!app.options.noBrowser)
        open_browser(&app);

    {
        int messageResult = GetMessageW(&message, 0, 0, 0);
        while (messageResult > 0)
        {
            TranslateMessage(&message);
            DispatchMessageW(&message);
            messageResult = GetMessageW(&message, 0, 0, 0);
        }
        if (!app.shutdownStarted)
        {
            shutdown_app(&app, messageResult < 0 ?
                         SHUTDOWN_REASON_MESSAGE_ERROR :
                         SHUTDOWN_REASON_MESSAGE_QUIT);
            if (app.window)
                DestroyWindow(app.window);
        }
        g_app = 0;
        return messageResult < 0 ? 1 : (int)message.wParam;
    }
}
