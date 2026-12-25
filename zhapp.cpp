#define _WIN32_WINNT 0x0601

#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#include <winver.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "zip_archive.h"
#include "fs_gateway.h"
#include "debug_log.h"
#include "foreground_attach.h"
#include "compat_stl.h"
#include "resource.h"
#include "wdk_fixes_last_include.h"

#pragma comment(lib, "version.lib")

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "advapi32.lib")

static const UINT WM_ZHAPP_TRAY = WM_APP + 1;
static const UINT WM_ZHAPP_PERMISSION = WM_APP + 2;
static const UINT WM_ZHAPP_NATIVE_DIALOG = WM_APP + 3;
static const UINT WM_ZHAPP_WINDOW = WM_APP + 4;
static const UINT WM_ZHAPP_SHUTDOWN = WM_APP + 5;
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
static const size_t MAX_LAUNCH_URL = 8192;
static const size_t MAX_PERMISSION_MANIFEST_BYTES = 64 * 1024;
static const wchar_t SHUTDOWN_LOG_NAME[] = L"zhapp-shutdown.log";
static const wchar_t LAUNCHER_SETTINGS_DIRECTORY[] = L"zhapp";
static const wchar_t LAUNCHER_SETTINGS_FILE[] = L"settings.ini";

enum BrowserChoice
{
    BROWSER_AUTOMATIC,
    BROWSER_EDGE,
    BROWSER_CHROME,
    BROWSER_DEFAULT,
    BROWSER_TABLESS
};

enum PresentationMode
{
    PRESENTATION_APP,
    PRESENTATION_BROWSER
};

enum WindowMode
{
    WINDOW_EXPLICIT,
    WINDOW_MAXIMIZED,
    WINDOW_FULLSCREEN
};

struct LauncherSettings
{
    int browser;
    int presentation;
    int window;
    int width;
    int height;

    LauncherSettings() : browser(BROWSER_AUTOMATIC),
                         presentation(PRESENTATION_APP),
                         window(WINDOW_EXPLICIT), width(1280), height(800) {}
};

/* This is deliberately served by the native listener instead of the archive:
   an application cannot accidentally replace the keep-alive and recovery
   behavior by adding a member named __zhapp/runtime.js. */
static const char ZHAPP_RUNTIME_JS[] =
    "(function (global) {\n"
    "  'use strict';\n"
    "\n"
    "  var DEFAULT_IDLE_TIMEOUT_SECONDS = 60 * 60;\n"
    "  var DEFAULT_REQUEST_TIMEOUT_SECONDS = 10;\n"
    "  var DEFAULT_RECOVERY_DELAY_MILLISECONDS = 500;\n"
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
    "  var recoveryTimer = null;\n"
    "  var recoveryHost = null;\n"
    "  var recoveryRoot = null;\n"
    "  var recoveryCommandField = null;\n"
    "  var recoveryCopyStatus = null;\n"
    "  var recoveryOutage = false;\n"
    "  var recoveryDismissed = false;\n"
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
    "  function emit(name, detail, cancelable) {\n"
    "    var event;\n"
    "    var listeners = callbacks[name] || [];\n"
    "    var index;\n"
    "    if (cancelable) {\n"
    "      detail = detail || {};\n"
    "      detail.defaultPrevented = false;\n"
    "      detail.preventDefault = function () { detail.defaultPrevented = true; };\n"
    "    }\n"
    "    if (global.dispatchEvent && global.CustomEvent) {\n"
    "      event = new global.CustomEvent(name, { detail: detail, cancelable: !!cancelable });\n"
    "      global.dispatchEvent(event);\n"
    "      if (event.defaultPrevented && detail && detail.preventDefault) detail.preventDefault();\n"
    "    }\n"
    "    for (index = 0; index < listeners.length; ++index)\n"
    "      listeners[index](detail);\n"
    "    return event;\n"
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
    "      lastFailureAt: state.lastFailureAt,\n"
    "      disconnected: recoveryOutage,\n"
    "      recoveryVisible: !!recoveryHost\n"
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
    "      recover();\n"
    "      emit('zhapp:ping-success', { attempt: state.attempts, status: response.status,\n"
    "        startedAt: startedAt, finishedAt: finishedAt });\n"
    "      return { ok: true, status: response.status };\n"
    "    }, function (error) {\n"
    "      var finishedAt = Date.now();\n"
    "      state.failures += 1;\n"
    "      state.lastFailureAt = finishedAt;\n"
    "      emit('zhapp:ping-failure', { attempt: state.attempts, error: error,\n"
    "        startedAt: startedAt, finishedAt: finishedAt });\n"
    "      if (running) scheduleRecovery(error);\n"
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
    "  function fullRestartCommand() {\n"
    "    var command = restartCommandCache === null ? '' : String(restartCommandCache).replace(/\\s+$/, '');\n"
    "    if (!command || !token || command.indexOf(token) !== -1 || !/--resume-token$/.test(command)) return '';\n"
    "    return command + ' ' + token;\n"
    "  }\n"
    "\n"
    "  function setRecoveryCommand(command) {\n"
    "    if (!recoveryCommandField) return;\n"
    "    recoveryCommandField.value = command || 'The restart command is not available.';\n"
    "    recoveryCommandField.textContent = recoveryCommandField.value;\n"
    "  }\n"
    "\n"
    "  function copyRecoveryCommand(command) {\n"
    "    var fallback = function () {\n"
    "      var field;\n"
    "      var parent;\n"
    "      var copied = false;\n"
    "      if (!global.document || !global.document.createElement || !global.document.execCommand)\n"
    "        return false;\n"
    "      field = global.document.createElement('textarea');\n"
    "      field.value = command;\n"
    "      field.setAttribute('readonly', '');\n"
    "      field.style.position = 'fixed';\n"
    "      field.style.left = '-10000px';\n"
    "      parent = global.document.body || global.document.documentElement;\n"
    "      if (!parent) return false;\n"
    "      parent.appendChild(field);\n"
    "      field.focus();\n"
    "      field.select();\n"
    "      try { copied = !!global.document.execCommand('copy'); } catch (error) { copied = false; }\n"
    "      if (field.parentNode) field.parentNode.removeChild(field);\n"
    "      return copied;\n"
    "    };\n"
    "    var clipboard = global.navigator && global.navigator.clipboard;\n"
    "    if (clipboard && typeof clipboard.writeText === 'function') {\n"
    "      try {\n"
    "        return global.Promise.resolve(clipboard.writeText(command)).then(function () { return true; },\n"
    "          function () { return fallback(); });\n"
    "      } catch (error) {}\n"
    "    }\n"
    "    return global.Promise.resolve(fallback());\n"
    "  }\n"
    "\n"
    "  function removeRecoveryUi() {\n"
    "    if (recoveryTimer !== null) {\n"
    "      global.clearTimeout(recoveryTimer);\n"
    "      recoveryTimer = null;\n"
    "    }\n"
    "    if (recoveryHost && recoveryHost.parentNode) recoveryHost.parentNode.removeChild(recoveryHost);\n"
    "    recoveryHost = null;\n"
    "    recoveryRoot = null;\n"
    "    recoveryCommandField = null;\n"
    "    recoveryCopyStatus = null;\n"
    "  }\n"
    "\n"
    "  function showRecoveryUi() {\n"
    "    var document = global.document;\n"
    "    var parent;\n"
    "    var style;\n"
    "    var panel;\n"
    "    var title;\n"
    "    var message;\n"
    "    var label;\n"
    "    var copyButton;\n"
    "    var dismissButton;\n"
    "    var actions;\n"
    "    var hint;\n"
    "    var command;\n"
    "    if (recoveryDismissed || recoveryHost || !document || !document.createElement) return;\n"
    "    parent = document.body || document.documentElement;\n"
    "    if (!parent) return;\n"
    "    recoveryHost = document.createElement('div');\n"
    "    recoveryHost.setAttribute('data-zhapp-recovery', '');\n"
    "    recoveryHost.style.position = 'fixed';\n"
    "    recoveryHost.style.zIndex = '2147483647';\n"
    "    recoveryHost.style.left = '0';\n"
    "    recoveryHost.style.top = '0';\n"
    "    recoveryHost.style.width = '100%';\n"
    "    recoveryHost.style.pointerEvents = 'none';\n"
    "    recoveryRoot = recoveryHost;\n"
    "    if (typeof recoveryHost.attachShadow === 'function') {\n"
    "      try { recoveryRoot = recoveryHost.attachShadow({ mode: 'closed' }); } catch (error) {}\n"
    "    }\n"
    "    style = document.createElement('style');\n"
    "    style.textContent =\n"
    "      '[data-zhapp-recovery-panel]{font:14px/1.4 system-ui,sans-serif;max-width:420px;margin:16px auto;padding:16px;color:#172033;background:#fff;border:1px solid #c4ccd8;border-radius:8px;box-shadow:0 8px 28px rgba(0,0,0,.28);pointer-events:auto}' +\n"
    "      '[data-zhapp-recovery-panel] h2{margin:0 0 8px;font-size:18px}' +\n"
    "      '[data-zhapp-recovery-panel] p{margin:8px 0}' +\n"
    "      '[data-zhapp-recovery-command]{display:block;width:100%;min-height:72px;box-sizing:border-box;margin:10px 0;padding:8px;font:12px/1.35 Consolas,monospace;resize:vertical}' +\n"
    "      '[data-zhapp-recovery-actions]{display:flex;gap:8px;align-items:center;flex-wrap:wrap}' +\n"
    "      '[data-zhapp-recovery-actions] button{padding:7px 10px;cursor:pointer}' +\n"
    "      '[data-zhapp-recovery-status]{font-size:12px;color:#526277}' +\n"
    "      '@media(prefers-color-scheme:dark){[data-zhapp-recovery-panel]{color:#edf2f7;background:#202b3a;border-color:#56657a}}';\n"
    "    recoveryRoot.appendChild(style);\n"
    "    panel = document.createElement('section');\n"
    "    panel.setAttribute('data-zhapp-recovery-panel', '');\n"
    "    panel.setAttribute('role', 'alertdialog');\n"
    "    panel.setAttribute('aria-live', 'assertive');\n"
    "    title = document.createElement('h2');\n"
    "    title.textContent = 'zhapp server disconnected';\n"
    "    panel.appendChild(title);\n"
    "    message = document.createElement('p');\n"
    "    message.textContent = 'The local server is no longer responding. Reactivate it with this command:';\n"
    "    panel.appendChild(message);\n"
    "    label = document.createElement('textarea');\n"
    "    label.setAttribute('data-zhapp-recovery-command', '');\n"
    "    label.setAttribute('readonly', '');\n"
    "    label.setAttribute('aria-label', 'zhapp reactivation command');\n"
    "    recoveryCommandField = label;\n"
    "    panel.appendChild(label);\n"
    "    actions = document.createElement('div');\n"
    "    actions.setAttribute('data-zhapp-recovery-actions', '');\n"
    "    copyButton = document.createElement('button');\n"
    "    copyButton.type = 'button';\n"
    "    copyButton.textContent = 'Copy command';\n"
    "    copyButton.addEventListener('click', function () {\n"
    "      command = fullRestartCommand();\n"
    "      if (!command) {\n"
    "        if (recoveryCopyStatus) recoveryCopyStatus.textContent = 'The restart command is unavailable.';\n"
    "        return;\n"
    "      }\n"
    "      copyRecoveryCommand(command).then(function (copied) {\n"
    "        if (recoveryCopyStatus) recoveryCopyStatus.textContent = copied ? 'Copied.' : 'Copy failed; select the command and copy it manually.';\n"
    "      });\n"
    "    });\n"
    "    actions.appendChild(copyButton);\n"
    "    dismissButton = document.createElement('button');\n"
    "    dismissButton.type = 'button';\n"
    "    dismissButton.textContent = 'Dismiss';\n"
    "    dismissButton.addEventListener('click', function () {\n"
    "      recoveryDismissed = true;\n"
    "      removeRecoveryUi();\n"
    "    });\n"
    "    actions.appendChild(dismissButton);\n"
    "    recoveryCopyStatus = document.createElement('span');\n"
    "    recoveryCopyStatus.setAttribute('data-zhapp-recovery-status', '');\n"
    "    recoveryCopyStatus.setAttribute('role', 'status');\n"
    "    actions.appendChild(recoveryCopyStatus);\n"
    "    panel.appendChild(actions);\n"
    "    hint = document.createElement('p');\n"
    "    hint.textContent = 'Press Win+R, paste the command, and press Enter. Leave this page open, then reload it.';\n"
    "    panel.appendChild(hint);\n"
    "    recoveryRoot.appendChild(panel);\n"
    "    parent.appendChild(recoveryHost);\n"
    "    setRecoveryCommand(fullRestartCommand());\n"
    "  }\n"
    "\n"
    "  function scheduleRecovery(error) {\n"
    "    var detail;\n"
    "    if (recoveryOutage) return;\n"
    "    recoveryOutage = true;\n"
    "    recoveryDismissed = false;\n"
    "    detail = { error: error, attempt: state.attempts };\n"
    "    emit('zhapp:disconnect', detail, true);\n"
    "    if (detail.defaultPrevented || !global.document) return;\n"
    "    recoveryTimer = global.setTimeout(function () {\n"
    "      recoveryTimer = null;\n"
    "      showRecoveryUi();\n"
    "    }, DEFAULT_RECOVERY_DELAY_MILLISECONDS);\n"
    "  }\n"
    "\n"
    "  function recover() {\n"
    "    if (!recoveryOutage) return;\n"
    "    recoveryOutage = false;\n"
    "    recoveryDismissed = false;\n"
    "    removeRecoveryUi();\n"
    "    emit('zhapp:reconnect', snapshot());\n"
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
    "      setRecoveryCommand(fullRestartCommand());\n"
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
    SHUTDOWN_REASON_STARTUP_WINDOW_FAILURE,
    SHUTDOWN_REASON_WINDOW_GONE,
    SHUTDOWN_REASON_API_SHUTDOWN
};

struct Options
{
    wchar_t contentPath[MAX_PATH * 4];
    wchar_t readyFile[MAX_PATH * 4];
    char resumeToken[64];
    std::vector<std::wstring> applicationArguments;
    LauncherSettings launcher;
    int port;
    DWORD idleSeconds;
    bool noBrowser;
    bool hasContent;
    bool hasResumeToken;
    bool fsGateway;
    bool hasAllowSpec;
    unsigned long allowAccess;
    bool hasReadyFile;
    bool browserOverride;
    bool presentationOverride;
    bool windowOverride;
    bool windowSizeOverride;
    bool showHelp;
    bool showVersion;

    Options() : port(DEFAULT_PORT), idleSeconds(DEFAULT_IDLE_SECONDS),
                noBrowser(false), hasContent(false), hasResumeToken(false),
                fsGateway(true), hasReadyFile(false), browserOverride(false),
                presentationOverride(false), windowOverride(false),
                windowSizeOverride(false), showHelp(false), showVersion(false),
                hasAllowSpec(false), allowAccess(0)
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
    if (ascii_equal_ci(dot, ".html") || ascii_equal_ci(dot, ".htm") ||
        ascii_equal_ci(dot, ".happ"))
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
                   wide_ascii_equal_ci(dot, L".htm") ||
                   wide_ascii_equal_ci(dot, L".happ"));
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

/* Temporary stack-headroom probe for the native-open chain measurement pass.
   Reads NT_TIB via NtCurrentTeb() (already exposed by windows.h) instead of
   the Win8+ GetCurrentThreadStackLimits so the pass runs on the Win7 target.
   DELETE after the measurement pass. */
static void trace_stack(const char *tag)
{
    char detail[128];
    PNT_TIB tib = (PNT_TIB)NtCurrentTeb();
    /* StackBase - StackLimit is the committed extent.  Windows lowers
       StackLimit as deeper pages are touched, so this is the monotonic
       high-water mark of stack actually used by this thread -- the number
       that must stay under the stack reserve. */
    unsigned __int64 committed =
        (unsigned __int64)((char *)tib->StackBase - (char *)tib->StackLimit);
    _snprintf(detail, sizeof(detail) - 1,
              "%s committed=%I64u", tag, committed);
    detail[sizeof(detail) - 1] = 0;
    ZhappTraceEvent(__FILE__, (unsigned long)__LINE__, "stack", detail);
}

/* TEMPORARY stack-math calibration: a known 128 KB volatile array proves the
   committed extent (StackBase - StackLimit) tracks real stack growth.  The
   volatile writes stop /O2 from eliding the array.  DELETE after the pass. */
static __declspec(noinline) void trace_stack_callee(void)
{
    volatile char big[131072];
    big[0] = 1;
    big[131071] = 2;
    trace_stack("callee-entry");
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
    bool SniffTitle(wchar_t *title, size_t capacity) const;
    void SetFsGateway(ZhappFsGateway *gateway);
    /* Single-shot window-marker lookup: 1 matched, 0 not yet, -1 disabled.
       Runs on the request thread; must not touch UI-thread-owned state. */
    typedef int (*WindowMarkerHandler)(void *opaque, const char *marker);
    void SetWindowMarkerHandler(WindowMarkerHandler handler, void *opaque);
    /* Unconditional shutdown request. Runs on the request thread; must only
       post to the UI thread, never touch UI-thread-owned state. */
    typedef void (*ShutdownHandler)(void *opaque);
    void SetShutdownHandler(ShutdownHandler handler, void *opaque);
    void SetApplicationArguments(const std::vector<std::wstring> &arguments);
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
    WindowMarkerHandler windowMarkerHandler_;
    void *windowMarkerOpaque_;
    ShutdownHandler shutdownHandler_;
    void *shutdownOpaque_;
    char url_[128];
    wchar_t executablePath_[MAX_PATH * 4];
    wchar_t archivePath_[MAX_PATH * 4];
    ZipArchive archive_;
    std::vector<std::wstring> applicationArguments_;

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
    bool SendWindowResult(SOCKET socket, int result);
    bool SendShutdownAck(SOCKET socket);
    bool IsAuthorized(const char *request) const;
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
                              port_(0), singleFile_(false), fsGateway_(0),
                              windowMarkerHandler_(0), windowMarkerOpaque_(0),
                              shutdownHandler_(0), shutdownOpaque_(0)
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

void ZhappServer::SetApplicationArguments(
    const std::vector<std::wstring> &arguments)
{
    size_t i;
    applicationArguments_.clear();
    for (i = 0; i < arguments.size(); ++i)
        applicationArguments_.push_back(arguments[i]);
}

void ZhappServer::OnResume(ULONGLONG now)
{
    InterlockedExchange64(&resumeGraceUntilMs_,
                           (LONGLONG)(now + RESUME_GRACE_MILLISECONDS));
}

static bool append_command_text(char *buffer, size_t capacity, size_t *used,
                                const char *text, size_t length)
{
    if (!buffer || !used || !text || *used >= capacity ||
        length >= capacity - *used)
        return false;
    if (length)
        CopyMemory(buffer + *used, text, length);
    *used += length;
    buffer[*used] = 0;
    return true;
}

static bool append_command_char(char *buffer, size_t capacity, size_t *used,
                                char value)
{
    return append_command_text(buffer, capacity, used, &value, 1);
}

static bool append_command_backslashes(char *buffer, size_t capacity,
                                       size_t *used, size_t count)
{
    while (count)
    {
        if (!append_command_char(buffer, capacity, used, '\\'))
            return false;
        --count;
    }
    return true;
}

/* Quote one argument using the CommandLineToArgvW backslash/quote rules so
   restart commands preserve spaces, quotes, and trailing backslashes. */
static bool append_quoted_command_argument(char *buffer, size_t capacity,
                                            size_t *used, const char *value)
{
    size_t backslashes = 0;
    const char *cursor;
    if (!append_command_char(buffer, capacity, used, '"'))
        return false;
    for (cursor = value ? value : ""; *cursor; ++cursor)
    {
        if (*cursor == '\\')
        {
            ++backslashes;
            continue;
        }
        if (*cursor == '"')
        {
            if (!append_command_backslashes(buffer, capacity, used,
                                            backslashes * 2 + 1) ||
                !append_command_char(buffer, capacity, used, '"'))
                return false;
            backslashes = 0;
        }
        else
        {
            if (!append_command_backslashes(buffer, capacity, used,
                                            backslashes))
                return false;
            backslashes = 0;
            if (!append_command_char(buffer, capacity, used, *cursor))
                return false;
        }
    }
    if (!append_command_backslashes(buffer, capacity, used, backslashes * 2))
        return false;
    return append_command_char(buffer, capacity, used, '"');
}

bool ZhappServer::BuildRestartCommand(char *buffer, size_t capacity) const
{
    char executableUtf8[MAX_PATH * 8];
    char contentUtf8[MAX_PATH * 8];
    char argumentUtf8[MAX_LAUNCH_URL];
    size_t used;
    size_t i;
    int length;

    if (!buffer || capacity < 2 || !executablePath_[0] || !archivePath_[0] ||
        !wide_to_utf8_text(executablePath_, executableUtf8,
                           sizeof(executableUtf8)) ||
        !wide_to_utf8_text(archivePath_, contentUtf8, sizeof(contentUtf8)))
        return false;
    length = _snprintf(buffer, capacity - 1,
                       "\"%s\" \"%s\" --port %d --no-browser "
                       "--idle-timeout %lu",
                       executableUtf8, contentUtf8, port_,
                       (unsigned long)idleSeconds_);
    if (length < 0 || (size_t)length >= capacity - 1)
        return false;
    used = (size_t)length;
    buffer[used] = 0;
    for (i = 0; i < applicationArguments_.size(); ++i)
    {
        if (!wide_to_utf8_text(applicationArguments_[i].c_str(), argumentUtf8,
                               sizeof(argumentUtf8)) ||
            !append_command_text(buffer, capacity, &used, " --app-arg ",
                                 strlen(" --app-arg ")) ||
            !append_quoted_command_argument(buffer, capacity, &used,
                                             argumentUtf8))
            return false;
    }
    if (!append_command_text(buffer, capacity, &used, " --resume-token\r\n",
                             strlen(" --resume-token\r\n")))
        return false;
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
                 !ascii_extension_equal(dot, ".htm") &&
                 !ascii_extension_equal(dot, ".happ")))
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
                 _wcsicmp(dot, L".htm") != 0 &&
                 _wcsicmp(dot, L".happ") != 0))
        return false;
    stemLength = (size_t)(dot - entry);
    if (stemLength + wcslen(L".permissions") + 1 > capacity)
        return false;
    CopyMemory(result, entry, stemLength * sizeof(wchar_t));
    wcscpy(result + stemLength, L".permissions");
    return true;
}

/* Per-application storage file: "<content stem>.storage" beside the content
   file or archive on disk.  It is never part of the application identity. */
static bool configure_gateway_storage(const ZhappServer *server,
                                      ZhappFsGateway *gateway)
{
    wchar_t path[MAX_PATH * 4];
    char utf8[MAX_PATH * 8];
    LPCWSTR content = server->ArchivePath();
    const wchar_t *backslash;
    const wchar_t *slash;
    const wchar_t *dot;
    size_t stemLength;
    if (!content || !content[0])
        return false;
    backslash = wcsrchr(content, L'\\');
    slash = wcsrchr(content, L'/');
    if (backslash > slash)
        slash = backslash;
    dot = wcsrchr(content, L'.');
    stemLength = (dot && (!slash || dot > slash)) ? (size_t)(dot - content)
                                                   : wcslen(content);
    if (stemLength + wcslen(L".storage") + 1 > sizeof(path) / sizeof(path[0]))
        return false;
    CopyMemory(path, content, stemLength * sizeof(wchar_t));
    wcscpy(path + stemLength, L".storage");
    return wide_to_utf8_text(path, utf8, sizeof(utf8)) &&
           gateway->SetStoragePath(utf8);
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
    bool hasWindow;
    int window;
    int width;
    int height;

    PermissionManifest() : access(0), scope(0), present(false),
                           hasWindow(false), window(WINDOW_EXPLICIT),
                           width(0), height(0) {}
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

static bool parse_positive_decimal(const char *value, int *result)
{
    unsigned long number = 0;
    if (!value || !*value || !result)
        return false;
    while (*value)
    {
        if (*value < '0' || *value > '9')
            return false;
        number = number * 10 + (unsigned long)(*value - '0');
        if (number > 10000)
            return false;
        ++value;
    }
    if (!number)
        return false;
    *result = (int)number;
    return true;
}

static bool parse_manifest_window(const std::string &source, size_t begin,
                                  size_t end, PermissionManifest *manifest)
{
    char value[64];
    size_t length;
    const char *separator;
    int width;
    int height;
    if (!manifest || end < begin)
        return false;
    length = end - begin;
    if (!length || length >= sizeof(value))
        return false;
    memcpy(value, source.data() + begin, length);
    value[length] = 0;
    if (strcmp(value, "maximized") == 0)
    {
        manifest->window = WINDOW_MAXIMIZED;
        manifest->width = 0;
        manifest->height = 0;
    }
    else if (strcmp(value, "fullscreen") == 0)
    {
        manifest->window = WINDOW_FULLSCREEN;
        manifest->width = 0;
        manifest->height = 0;
    }
    else if (strcmp(value, "explicit") == 0)
    {
        manifest->window = WINDOW_EXPLICIT;
        manifest->width = 0;
        manifest->height = 0;
    }
    else
    {
        separator = strchr(value, 'x');
        if (!separator)
            separator = strchr(value, 'X');
        if (!separator || separator == value || !separator[1])
            return false;
        {
            char left[16];
            size_t leftLength = (size_t)(separator - value);
            if (leftLength >= sizeof(left))
                return false;
            memcpy(left, value, leftLength);
            left[leftLength] = 0;
            if (!parse_positive_decimal(left, &width) ||
                !parse_positive_decimal(separator + 1, &height))
                return false;
        }
        manifest->window = WINDOW_EXPLICIT;
        manifest->width = width;
        manifest->height = height;
    }
    manifest->hasWindow = true;
    return true;
}

static bool parse_permission_manifest(const ByteBuffer &bytes,
                                     PermissionManifest *manifest)
{
    std::string text;
    size_t offset;
    size_t textStart;
    bool haveRead = false;
    bool haveWrite = false;
#ifdef ZHAPP_FILE_MANAGER
    bool haveExec = false;
#endif
    bool haveScope = false;
    bool haveWindow = false;
    bool read = false;
    bool write = false;
#ifdef ZHAPP_FILE_MANAGER
    bool exec = false;
#endif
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
#ifdef ZHAPP_FILE_MANAGER
                else if (permission_slice_equal(text, keyBegin, keyEnd, "exec"))
                {
                    if (haveExec || valueEnd - valueBegin > 5)
                        return false;
                    parsedBool = permission_slice_equal(text, valueBegin,
                                                        valueEnd, "true");
                    if (!parsedBool && !permission_slice_equal(text, valueBegin,
                                                               valueEnd, "false"))
                        return false;
                    exec = parsedBool;
                    haveExec = true;
                }
#endif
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
#ifdef ZHAPP_FILE_MANAGER
                    else if (permission_slice_equal(text, valueBegin, valueEnd,
                                                    "all_drives"))
                        manifest->scope = ZhappFsGateway::PermissionAllDrives;
#endif
                    else
                        return false;
                    haveScope = true;
                }
                else if (permission_slice_equal(text, keyBegin, keyEnd, "window"))
                {
                    if (haveWindow || !parse_manifest_window(text, valueBegin,
                                                              valueEnd, manifest))
                        return false;
                    haveWindow = true;
                }
                else
                    return false;
            }
        }
        offset = lineEnd < text.size() ? lineEnd + 1 : text.size();
    }
#ifdef ZHAPP_FILE_MANAGER
    if (!haveScope || (!haveRead && !haveWrite && !haveExec))
        return false;
    manifest->access = (read ? ZhappFsGateway::PermissionRead : 0) |
                       (write ? ZhappFsGateway::PermissionWrite : 0) |
                       (exec ? ZhappFsGateway::PermissionExec : 0);
#else
    if (!haveRead || !haveWrite || !haveScope)
        return false;
    manifest->access = (read ? ZhappFsGateway::PermissionRead : 0) |
                       (write ? ZhappFsGateway::PermissionWrite : 0);
#endif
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

static const size_t MAX_TITLE_SNIFF_FILE_BYTES = 65536;
static const size_t MAX_TITLE_SNIFF_ENTRY_BYTES = 262144;

/* Pulls the text of the first <title> element out of an HTML head.  Whitespace
   runs collapse to one space (as a browser does) and the text stops at the
   first entity so an encoded title still matches by prefix. */
static bool extract_html_title(const char *text, size_t length, char *title,
                               size_t capacity)
{
    size_t i = 0;
    size_t out = 0;
    bool found = false;
    bool pendingSpace = false;
    if (!text || !title || capacity < 2)
        return false;
    title[0] = 0;
    while (i + 7 <= length)
    {
        char after = text[i + 6];
        if (text[i] == '<' && _strnicmp(text + i, "<title", 6) == 0 &&
            (after == '>' || after == ' ' || after == '\t' ||
             after == '\r' || after == '\n'))
        {
            found = true;
            break;
        }
        ++i;
    }
    if (!found)
        return false;
    i += 6;
    while (i < length && text[i] != '>')
        ++i;
    if (i >= length)
        return false;
    for (++i; i < length && text[i] != '<' && text[i] != '&'; ++i)
    {
        unsigned char ch = (unsigned char)text[i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n')
        {
            pendingSpace = out > 0;
            continue;
        }
        if (ch < 32)
            continue;
        if (pendingSpace)
        {
            if (out + 2 >= capacity)
                break;
            title[out++] = ' ';
            pendingSpace = false;
        }
        if (out + 1 >= capacity)
            break;
        title[out++] = (char)ch;
    }
    title[out] = 0;
    return out > 0;
}

/* Best-effort: the page title of the index document, used only to recognize
   the browser window that was launched for it.  False means "no title". */
bool ZhappServer::SniffTitle(wchar_t *title, size_t capacity) const
{
    ByteBuffer contents;
    char utf8[256];
    if (!title || capacity < 2)
        return false;
    title[0] = 0;
    if (singleFile_)
    {
        HANDLE file = CreateFileW(archivePath_, GENERIC_READ, FILE_SHARE_READ,
                                  0, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, 0);
        char chunk[4096];
        DWORD read = 0;
        if (file == INVALID_HANDLE_VALUE)
            return false;
        while (contents.Size() < MAX_TITLE_SNIFF_FILE_BYTES &&
               ReadFile(file, chunk, sizeof(chunk), &read, 0) && read &&
               contents.Append(chunk, read))
        {
        }
        CloseHandle(file);
    }
    else
    {
        char index[260];
        bool present = false;
        if (!archive_.FindIndex(archive_.RootPrefix(), index, sizeof(index)) ||
            !archive_.ReadEntry(index, false, &contents,
                                MAX_TITLE_SNIFF_ENTRY_BYTES, &present) ||
            !present)
            return false;
    }
    return extract_html_title(contents.Data(), contents.Size(), utf8,
                              sizeof(utf8)) &&
           utf8_to_wide_text(utf8, title, (int)capacity);
}

void ZhappServer::SetFsGateway(ZhappFsGateway *gateway)
{
    fsGateway_ = gateway;
}

void ZhappServer::SetWindowMarkerHandler(WindowMarkerHandler handler,
                                         void *opaque)
{
    windowMarkerHandler_ = handler;
    windowMarkerOpaque_ = opaque;
}

void ZhappServer::SetShutdownHandler(ShutdownHandler handler, void *opaque)
{
    shutdownHandler_ = handler;
    shutdownOpaque_ = opaque;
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
    return ascii_starts_ci(space + 1, "/__zhapp/fs/v1/") ||
           ascii_starts_ci(space + 1, "/__zhapp/storage ") ||
           ascii_starts_ci(space + 1, "/__zhapp/clipboard/");
}

/* Graceful close.  Closing a socket that still has unread request bytes
   (an early reject that never read the body) makes Winsock send RST instead
   of FIN, and the client can lose the reply it was already sent (10054).
   So: send FIN after the reply, drain whatever the client is still sending
   (bounded in bytes and time), then let the caller closesocket().
   Returns the number of bytes drained. */
static size_t graceful_shutdown_drain(SOCKET socket)
{
    const size_t kDrainCap = 256 * 1024;
    const DWORD kDrainTimeoutMs = 1000;
    char drain[512];
    size_t total = 0;
    DWORD timeout = kDrainTimeoutMs;

    shutdown(socket, SD_SEND);
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout,
               sizeof(timeout));
    while (total < kDrainCap)
    {
        int n = recv(socket, drain, (int)sizeof(drain), 0);
        if (n <= 0)
            break;
        total += (size_t)n;
    }
    return total;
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
    graceful_shutdown_drain(socket);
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

bool ZhappServer::IsAuthorized(const char *request) const
{
    char authorization[512];
    return fsGateway_ != 0 &&
           request_authorization(request, authorization,
                                 sizeof(authorization)) &&
           ascii_starts_ci(authorization, "Bearer ") &&
           constant_time_equal_text(authorization + 7,
                                    fsGateway_->Token());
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

bool ZhappServer::SendWindowResult(SOCKET socket, int result)
{
    static const char MATCHED[] = "{\"matched\":true}";
    static const char NOT_FOUND[] =
        "{\"matched\":false,\"reason\":\"not-found\"}";
    static const char DISABLED[] =
        "{\"matched\":false,\"reason\":\"disabled\"}";
    const char *body = result > 0 ? MATCHED :
                       result == 0 ? NOT_FOUND : DISABLED;
    char header[512];
    int length = _snprintf(header, sizeof(header) - 1,
                           "HTTP/1.1 200 OK\r\n"
                           "Content-Type: application/json; charset=utf-8\r\n"
                           "Cache-Control: no-store\r\n"
                           "Content-Length: %u\r\n"
                           "Connection: close\r\n\r\n",
                           (unsigned)strlen(body));
    if (length < 0)
        return false;
    header[sizeof(header) - 1] = 0;
    return send_all(socket, header, (size_t)length) &&
           send_all(socket, body, strlen(body));
}

bool ZhappServer::SendShutdownAck(SOCKET socket)
{
    static const char BODY[] = "{\"shutdown\":true}";
    char header[512];
    int length = _snprintf(header, sizeof(header) - 1,
                           "HTTP/1.1 200 OK\r\n"
                           "Content-Type: application/json; charset=utf-8\r\n"
                           "Cache-Control: no-store\r\n"
                           "Content-Length: %u\r\n"
                           "Connection: close\r\n\r\n",
                           (unsigned)strlen(BODY));
    if (length < 0)
        return false;
    header[sizeof(header) - 1] = 0;
    return send_all(socket, header, (size_t)length) &&
           send_all(socket, BODY, strlen(BODY));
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

static const DWORD WINDOW_MARKER_WAIT_MILLISECONDS = 1500;
static const DWORD WINDOW_MARKER_POLL_MILLISECONDS = 50;

/* Extracts the value of query parameter `name` from an HTTP target into
 * value[0..capacity). The value ends at '&' or the end of the target; no
 * percent-decoding is performed. Returns false when the parameter is
 * absent or does not fit. */
static bool query_parameter(const char *target, const char *name,
                            char *value, size_t capacity)
{
    const char *query;
    size_t nameLength;
    if (!target || !name || !value || !capacity)
        return false;
    value[0] = 0;
    query = strchr(target, '?');
    if (!query)
        return false;
    nameLength = strlen(name);
    for (++query; *query;)
    {
        const char *partEnd = strchr(query, '&');
        const char *equals = strchr(query, '=');
        const char *text;
        size_t keyLength;
        size_t valueLength;
        if (!partEnd)
            partEnd = query + strlen(query);
        if (!equals || equals > partEnd)
            equals = partEnd;
        keyLength = (size_t)(equals - query);
        if (keyLength == nameLength && memcmp(query, name, nameLength) == 0)
        {
            text = equals < partEnd ? equals + 1 : partEnd;
            valueLength = (size_t)(partEnd - text);
            if (valueLength >= capacity)
                return false;
            CopyMemory(value, text, valueLength);
            value[valueLength] = 0;
            return true;
        }
        query = *partEnd ? partEnd + 1 : partEnd;
    }
    return false;
}

/* Window markers are matched as substrings of real window titles, so only
 * long random-looking ids are accepted: the "zhapp-" prefix, 16 to 64
 * characters total, from [A-Za-z0-9_-]. */
static bool valid_window_marker(const char *text)
{
    static const char PREFIX[] = "zhapp-";
    size_t length;
    size_t i;
    if (!text)
        return false;
    length = strlen(text);
    if (length < 16 || length > 64 ||
        memcmp(text, PREFIX, sizeof(PREFIX) - 1) != 0)
        return false;
    for (i = 0; i < length; ++i)
    {
        char ch = text[i];
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-')
            continue;
        return false;
    }
    return true;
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
    /* Unconditional shutdown. This is the fallback, not the expected
       path: applications should register their windows
       (GET /__zhapp/window?id=) so closing the last one ends the server. */
    if (ascii_equal_ci(target, "/__zhapp/shutdown"))
    {
        if (!IsAuthorized(request))
        {
            SendError(socket, 401, "Unauthorized", "A valid bearer token is required\n");
            return;
        }
        if (!ascii_equal_ci(method, "POST"))
        {
            SendError(socket, 405, "Method Not Allowed", "POST only\n");
            return;
        }
        /* Reply first: the UI thread tears the server down as soon as the
           message is posted, so the 200 must already be on the wire. */
        SendShutdownAck(socket);
        if (shutdownHandler_)
            shutdownHandler_(shutdownOpaque_);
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
        if (!IsAuthorized(request))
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
    if (ascii_equal_ci(target, "/__zhapp/window") ||
        ascii_starts_ci(target, "/__zhapp/window?"))
    {
        char marker[128];
        DWORD waited;
        int found;
        if (!IsAuthorized(request))
        {
            SendError(socket, 401, "Unauthorized", "A valid bearer token is required\n");
            return;
        }
        if (!ascii_equal_ci(method, "GET"))
        {
            SendError(socket, 405, "Method Not Allowed", "GET only\n");
            return;
        }
        if (!query_parameter(target, "id", marker, sizeof(marker)) ||
            !valid_window_marker(marker))
        {
            SendError(socket, 400, "Bad Request", "A valid window id is required\n");
            return;
        }
        /* The OS window text updates asynchronously after the renderer
           changes the title, so poll briefly for the marker. Waiting on
           the stop event keeps shutdown immediate. */
        found = 0;
        waited = 0;
        for (;;)
        {
            if (windowMarkerHandler_)
                found = windowMarkerHandler_(windowMarkerOpaque_, marker);
            else
                found = -1;
            if (found != 0 || waited >= WINDOW_MARKER_WAIT_MILLISECONDS)
                break;
            if (stopEvent_ &&
                WaitForSingleObject(stopEvent_,
                                    WINDOW_MARKER_POLL_MILLISECONDS) != WAIT_TIMEOUT)
                return;
            waited += WINDOW_MARKER_POLL_MILLISECONDS;
        }
        SendWindowResult(socket, found);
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
    /* Best-effort watch on the browser window launched for --app mode. */
    std::wstring watchTitle;
    std::vector<HWND> watchIgnored;
    std::vector<HWND> watched;
    ULONGLONG watchScanUntil;
    /* Set once the watch is armed (PRESENTATION_APP launch or the test
       hook). Read from request threads; written once on the UI thread. */
    volatile LONG watchArmed;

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
                 hasStartupPermissionManifest(false), watchScanUntil(0),
                 watchArmed(0)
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
    ID_PERMISSION_ALL_DRIVES = 2007,
    ID_PERMISSION_EXEC = 2008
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

struct NativeDialogPrompt
{
    AppState *app;
    ZhappFsGateway::NativeDialogRequest request;
    char *selectedPathUtf8;
    size_t selectedPathCapacity;
    bool result;

    NativeDialogPrompt() : app(0), selectedPathUtf8(0),
                           selectedPathCapacity(0), result(false) {}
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
#ifdef ZHAPP_FILE_MANAGER
    LPCWSTR readLabel = L"Read files";
    LPCWSTR writeLabel = L"Change and delete files";
    LPCWSTR allLabel = L"All drives";
    const short scopeY = 96;
    const short folderY = 114;
    const short folderPathY = 133;
    const short drivesY = 158;
    const short buttonY = 196;
#else
    LPCWSTR readLabel = L"Read files and folders";
    LPCWSTR writeLabel = L"Modify files and folders";
    LPCWSTR allLabel = L"All local fixed drives";
    const short scopeY = 78;
    const short folderY = 96;
    const short folderPathY = 115;
    const short drivesY = 140;
    const short buttonY = 178;
#endif

    ZeroMemory(dialog, sizeof(*dialog));
    dialog->style = DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU |
                    DS_SETFONT;
#ifdef ZHAPP_FILE_MANAGER
    dialog->cdit = 12;
#else
    dialog->cdit = 11;
#endif
    dialog->x = 10;
    dialog->y = 10;
    dialog->cx = 360;
#ifdef ZHAPP_FILE_MANAGER
    dialog->cy = 238;
#else
    dialog->cy = 220;
#endif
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
                                    0x0080, readLabel);
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    BS_AUTOCHECKBOX | WS_TABSTOP,
                                    176, 54, 170, 16, ID_PERMISSION_WRITE,
                                    0x0080, writeLabel);
#ifdef ZHAPP_FILE_MANAGER
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    BS_AUTOCHECKBOX | WS_TABSTOP,
                                    8, 72, 170, 16, ID_PERMISSION_EXEC,
                                    0x0080, L"Run programs");
#endif
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE,
                                    8, scopeY, 100, 16, (WORD)-1, 0x0082,
                                    L"Scope:");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_GROUP | BS_AUTORADIOBUTTON | WS_TABSTOP,
                                    8, folderY, 190, 16, ID_PERMISSION_FOLDER,
                                    0x0080, L"Requested folder and children");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    ES_AUTOHSCROLL | ES_READONLY | WS_BORDER,
                                    8, folderPathY, 270, 18,
                                    ID_PERMISSION_FOLDER_PATH, 0x0081, L"");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_TABSTOP | BS_PUSHBUTTON,
                                    286, folderPathY, 66, 18, ID_PERMISSION_BROWSE,
                                    0x0080, L"Browse...");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    BS_AUTORADIOBUTTON | WS_TABSTOP,
                                    8, drivesY, 250, 16, ID_PERMISSION_ALL_DRIVES,
                                    0x0080, allLabel);
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_TABSTOP | BS_DEFPUSHBUTTON,
                                    208, buttonY, 68, 20, IDOK, 0x0080, L"Allow");
    cursor = permission_dialog_item(cursor, WS_CHILD | WS_VISIBLE |
                                    WS_TABSTOP | BS_PUSHBUTTON,
                                    284, buttonY, 68, 20, IDCANCEL, 0x0080, L"Deny");
    return cursor;
}

static void activate_modal_window(HWND window)
{
    FLASHWINFO flash;
    if (!window)
        return;
    SetWindowPos(window, HWND_TOP, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    SetForegroundWindow(window);
    BringWindowToTop(window);
    SetActiveWindow(window);
    if (GetForegroundWindow() == window)
        return;
    ZeroMemory(&flash, sizeof(flash));
    flash.cbSize = sizeof(flash);
    flash.hwnd = window;
    flash.dwFlags = FLASHW_CAPTION | FLASHW_TRAY;
    flash.uCount = 3;
    flash.dwTimeout = 0;
    FlashWindowEx(&flash);
}

static int CALLBACK permission_browse_callback(HWND window, UINT message,
                                               LPARAM, LPARAM data)
{
    if (message == BFFM_INITIALIZED)
    {
        activate_modal_window(window);
        SendMessageW(window, BFFM_SETSELECTIONW, TRUE, data);
    }
    return 0;
}

static UINT_PTR CALLBACK native_file_dialog_hook(HWND window, UINT message,
                                                 WPARAM, LPARAM)
{
    if (message == WM_INITDIALOG)
    {
        HWND dialog = GetAncestor(window, GA_ROOT);
        activate_modal_window(dialog ? dialog : window);
    }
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

static bool native_choose_file(HWND owner, unsigned long kind,
                               const std::wstring &initialDirectory,
                               const std::wstring &suggestedName,
                               const std::wstring &filter,
                               std::wstring *path)
{
    OPENFILENAMEW dialog;
    wchar_t selected[32768];
    trace_stack("native-choose-file-entry");
    ZeroMemory(&dialog, sizeof(dialog));
    ZeroMemory(selected, sizeof(selected));
    if (!suggestedName.empty() && !wcschr(suggestedName.c_str(), L'\\') &&
        !wcschr(suggestedName.c_str(), L'/') &&
        suggestedName.size() < sizeof(selected) / sizeof(selected[0]))
        wcscpy(selected, suggestedName.c_str());
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = filter.empty() ?
        L"All files (*.*)\0*.*\0\0" : filter.c_str();
    dialog.nFilterIndex = 1;
    dialog.lpstrFile = selected;
    dialog.nMaxFile = sizeof(selected) / sizeof(selected[0]);
    dialog.lpstrInitialDir = initialDirectory.empty() ? 0 : initialDirectory.c_str();
    dialog.lpstrTitle = kind == ZhappFsGateway::NativeDialogSaveFile ?
                        L"Save file" : L"Open file";
    dialog.Flags = OFN_EXPLORER | OFN_HIDEREADONLY | OFN_PATHMUSTEXIST;
    dialog.Flags |= OFN_ENABLEHOOK;
    dialog.lpfnHook = native_file_dialog_hook;
    if (kind == ZhappFsGateway::NativeDialogOpenFile)
        dialog.Flags |= OFN_FILEMUSTEXIST;
    else
        dialog.Flags |= OFN_OVERWRITEPROMPT;
    if (kind == ZhappFsGateway::NativeDialogSaveFile)
    {
        if (!GetSaveFileNameW(&dialog)) return false;
    }
    else if (!GetOpenFileNameW(&dialog))
        return false;
    path->assign(selected, wcslen(selected));
    return !path->empty();
}

static bool utf8_filter_to_wide(const char *value, size_t length,
                                std::wstring *filter)
{
    int count;
    if (!value || !length || length > 16384 || length > 0x7fffffffUL)
        return false;
    count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value,
                                (int)length, 0, 0);
    if (count <= 0) return false;
    filter->assign((size_t)count, L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value,
                            (int)length, &(*filter)[0], count) != count)
        return false;
    filter->push_back(L'\0');
    filter->push_back(L'\0');
    return true;
}

static bool native_choose_folder(HWND owner, const std::wstring &initial,
                                 std::wstring *folder)
{
    BROWSEINFOW browse;
    wchar_t displayName[32768];
    PIDLIST_ABSOLUTE item;
    ZeroMemory(&browse, sizeof(browse));
    ZeroMemory(displayName, sizeof(displayName));
    browse.hwndOwner = owner;
    browse.pszDisplayName = displayName;
    browse.lpszTitle = L"Choose folder";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    browse.lpfn = permission_browse_callback;
    browse.lParam = (LPARAM)(initial.empty() ? 0 : initial.c_str());
    item = SHBrowseForFolderW(&browse);
    if (!item) return false;
    if (!SHGetPathFromIDListW(item, displayName))
    {
        CoTaskMemFree(item);
        return false;
    }
    folder->assign(displayName, wcslen(displayName));
    CoTaskMemFree(item);
    return !folder->empty();
}

static bool run_native_dialog(NativeDialogPrompt *prompt)
{
    wchar_t initialDirectory[32768];
    wchar_t suggestedName[32768];
    std::wstring initial;
    std::wstring name;
    std::wstring filter;
    std::wstring selected;
    bool accepted = false;
    trace_stack("run-native-dialog-entry");
    if (!prompt || !prompt->app || !prompt->selectedPathUtf8 ||
        !prompt->selectedPathCapacity)
        return false;
    if (prompt->request.initialDirectoryUtf8 &&
        utf8_to_wide_text(prompt->request.initialDirectoryUtf8,
                          initialDirectory, sizeof(initialDirectory) / sizeof(initialDirectory[0])))
        initial.assign(initialDirectory, wcslen(initialDirectory));
    if (prompt->request.suggestedNameUtf8 &&
        utf8_to_wide_text(prompt->request.suggestedNameUtf8,
                          suggestedName, sizeof(suggestedName) / sizeof(suggestedName[0])))
        name.assign(suggestedName, wcslen(suggestedName));
    if (prompt->request.filterUtf8 && prompt->request.filterUtf8Length &&
        !utf8_filter_to_wide(prompt->request.filterUtf8,
                             prompt->request.filterUtf8Length, &filter))
        return false;
    {
        ZhappForegroundAttach foregroundAttach;
        if (prompt->request.kind == ZhappFsGateway::NativeDialogPickFolder)
            accepted = native_choose_folder(prompt->app->window, initial, &selected);
        else if (prompt->request.kind == ZhappFsGateway::NativeDialogOpenFile ||
                 prompt->request.kind == ZhappFsGateway::NativeDialogSaveFile)
            accepted = native_choose_file(prompt->app->window, prompt->request.kind,
                                          initial, name, filter, &selected);
    }
    TRACE_EVENT_DETAIL("native-picker-returned", accepted ? "accepted" : "refused");
    if (!accepted || !wide_to_utf8_text(selected.c_str(), prompt->selectedPathUtf8,
                                       (int)prompt->selectedPathCapacity))
        return false;
    prompt->result = true;
    return true;
}

static bool show_native_dialog(void *opaque,
                               const ZhappFsGateway::NativeDialogRequest *request,
                               char *selectedPathUtf8,
                               size_t selectedPathCapacity)
{
    AppState *app = (AppState *)opaque;
    NativeDialogPrompt prompt;
    if (!app || !request || !selectedPathUtf8 || !selectedPathCapacity || !app->window)
        return false;
    trace_stack("show-native-dialog-entry");
    TRACE_EVENT_DETAIL("show-native-dialog",
                       request->kind == 1 ? "open" : request->kind == 2 ? "save" : "folder");
    prompt.app = app;
    prompt.request = *request;
    prompt.selectedPathUtf8 = selectedPathUtf8;
    prompt.selectedPathCapacity = selectedPathCapacity;
    SendMessageW(app->window, WM_ZHAPP_NATIVE_DIALOG, 0, (LPARAM)&prompt);
    return prompt.result;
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
        activate_modal_window(window);
        SetWindowTextW(window, context->applicationName.c_str());
        SetDlgItemTextW(window, ID_PERMISSION_REQUEST_PATH,
                        context->requestedPath.c_str());
        SetDlgItemTextW(window, ID_PERMISSION_FOLDER_PATH,
                        context->folder.c_str());
#ifdef ZHAPP_FILE_MANAGER
        {
            bool allScope = context->requestedScope == ZhappFsGateway::PermissionAllFixedLocalDrives ||
                            context->requestedScope == ZhappFsGateway::PermissionAllDrives;
            SendDlgItemMessageW(window, ID_PERMISSION_FOLDER, BM_SETCHECK,
                                allScope ? BST_UNCHECKED : BST_CHECKED, 0);
            SendDlgItemMessageW(window, ID_PERMISSION_ALL_DRIVES, BM_SETCHECK,
                                allScope ? BST_CHECKED : BST_UNCHECKED, 0);
            EnableWindow(GetDlgItem(window, ID_PERMISSION_ALL_DRIVES),
                         context->requestedScope != ZhappFsGateway::PermissionFolder);
            EnableWindow(GetDlgItem(window, ID_PERMISSION_FOLDER), !allScope);
            EnableWindow(GetDlgItem(window, ID_PERMISSION_FOLDER_PATH), !allScope);
            EnableWindow(GetDlgItem(window, ID_PERMISSION_BROWSE), !allScope);
        }
#else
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
#endif
        SendDlgItemMessageW(window, ID_PERMISSION_READ, BM_SETCHECK,
                            (context->requestedAccess & ZhappFsGateway::PermissionRead) ?
                                BST_CHECKED : BST_UNCHECKED, 0);
        SendDlgItemMessageW(window, ID_PERMISSION_WRITE, BM_SETCHECK,
                            (context->requestedAccess & ZhappFsGateway::PermissionWrite) ?
                                BST_CHECKED : BST_UNCHECKED, 0);
#ifdef ZHAPP_FILE_MANAGER
        SendDlgItemMessageW(window, ID_PERMISSION_EXEC, BM_SETCHECK,
                            (context->requestedAccess & ZhappFsGateway::PermissionExec) ?
                                BST_CHECKED : BST_UNCHECKED, 0);
#endif
        EnableWindow(GetDlgItem(window, ID_PERMISSION_READ),
                     !(context->requestedAccess & ZhappFsGateway::PermissionRead));
        EnableWindow(GetDlgItem(window, ID_PERMISSION_WRITE),
                     !(context->requestedAccess & ZhappFsGateway::PermissionWrite));
#ifdef ZHAPP_FILE_MANAGER
        EnableWindow(GetDlgItem(window, ID_PERMISSION_EXEC),
                     !(context->requestedAccess & ZhappFsGateway::PermissionExec));
#endif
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
#ifdef ZHAPP_FILE_MANAGER
            if (SendDlgItemMessageW(window, ID_PERMISSION_EXEC, BM_GETCHECK, 0, 0) == BST_CHECKED)
                access |= ZhappFsGateway::PermissionExec;
#endif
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
#ifdef ZHAPP_FILE_MANAGER
                                              ZhappFsGateway::PermissionAllDrives;
#else
                                              ZhappFsGateway::PermissionAllFixedLocalDrives;
#endif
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

    if (!prompt || !prompt->app || !prompt->grant)
        return false;
    {
        ZhappForegroundAttach foregroundAttach;
        permission_dialog_template(templateData);
        result = DialogBoxIndirectParamW(prompt->app->instance,
                                         (DLGTEMPLATE *)templateData,
                                         prompt->app->window,
                                         permission_dialog_proc,
                                         (LPARAM)&prompt->dialog);
    }
    if (result != IDOK || !prompt->dialog.accepted)
        return false;
    prompt->grant->access = prompt->dialog.selectedAccess;
    prompt->grant->scope = prompt->dialog.selectedScope;
    prompt->grant->folderUtf8 =
        prompt->dialog.selectedScope == ZhappFsGateway::PermissionFolder ?
        prompt->dialog.folderUtf8.c_str() : 0;
    return true;
}

/* Headless grants carry the requested access at machine scope. The caller
   (test hook or --allow policy) has already decided the request is in
   policy; an explicit scope request is honored, else all drives. */
static void fill_auto_grant(const ZhappFsGateway::PermissionRequest *request,
                            ZhappFsGateway::PermissionGrant *grant)
{
    grant->access = request->access;
    grant->scope = request->scope ? request->scope :
#ifdef ZHAPP_FILE_MANAGER
                   ZhappFsGateway::PermissionAllDrives;
#else
                   ZhappFsGateway::PermissionAllFixedLocalDrives;
#endif
    grant->folderUtf8 = grant->scope == ZhappFsGateway::PermissionFolder ?
                        request->pathUtf8 : 0;
}

static bool show_permission_dialog(void *opaque,
                                   const ZhappFsGateway::PermissionRequest *request,
                                   ZhappFsGateway::PermissionGrant *grant)
{
    AppState *app = (AppState *)opaque;
    PermissionPrompt prompt;
    wchar_t requested[32768];
    DWORD shownAt;
    char detail[512];

    if (!app || !request || !grant)
        return false;

    /* The offline functional suite has no interactive desktop.  The
       environment hooks below stay test-only; --allow is the user-facing
       equivalent for headless runs. */
    if (getenv("ZHAPP_TEST_AUTO_GRANT") &&
        strcmp(getenv("ZHAPP_TEST_AUTO_GRANT"), "1") == 0)
    {
        fill_auto_grant(request, grant);
        return true;
    }
    if (app->options.hasAllowSpec)
    {
        /* The spec is the complete policy: grant within it, refuse outside
           it, never prompt. Exact, with no implication. */
        if ((request->access & ~app->options.allowAccess) != 0)
            return false;
        fill_auto_grant(request, grant);
        return true;
    }
    if (getenv("ZHAPP_TEST_AUTO_DENY") &&
        strcmp(getenv("ZHAPP_TEST_AUTO_DENY"), "1") == 0)
        return false;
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
    _snprintf(detail, sizeof(detail) - 1, "access=%lu path=%.400s",
              request->access,
              request->pathUtf8 ? request->pathUtf8 : "-");
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("permission-prompt", detail);
    shownAt = GetTickCount();
    SendMessageW(app->window, WM_ZHAPP_PERMISSION, 0, (LPARAM)&prompt);
    _snprintf(detail, sizeof(detail) - 1, "%s %lums",
              prompt.result ? "granted" : "refused",
              (unsigned long)(GetTickCount() - shownAt));
    detail[sizeof(detail) - 1] = 0;
    TRACE_EVENT_DETAIL("permission-decision", detail);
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
    dialog.lpstrFilter = L"zhapp content (*.zhapp;*.zip;*.happ;*.html;*.htm)\0*.zhapp;*.zip;*.happ;*.html;*.htm\0All files (*.*)\0*.*\0\0";
    dialog.lpstrFile = path;
    dialog.nMaxFile = capacity;
    dialog.lpstrTitle = L"Open zhapp content";
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY;
    return GetOpenFileNameW(&dialog) != FALSE;
}

static bool write_user_class_value(LPCWSTR subkey, LPCWSTR valueName,
                                   LPCWSTR value)
{
    HKEY key;
    LONG result;
    DWORD bytes;
    if (!subkey || !value)
        return false;
    result = RegCreateKeyExW(HKEY_CURRENT_USER, subkey, 0, 0, 0,
                             KEY_WRITE, 0, &key, 0);
    if (result != ERROR_SUCCESS)
        return false;
    bytes = (DWORD)((wcslen(value) + 1) * sizeof(wchar_t));
    result = RegSetValueExW(key, valueName, 0, REG_SZ,
                            (const BYTE *)value, bytes);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

static bool register_zhapp_file_associations()
{
    wchar_t executable[MAX_PATH * 4];
    wchar_t command[MAX_PATH * 4 + 32];
    wchar_t icon[MAX_PATH * 4 + 8];
    DWORD length;
    int written;
    length = GetModuleFileNameW(0, executable,
                                sizeof(executable) / sizeof(executable[0]));
    if (!length || length >= sizeof(executable) / sizeof(executable[0]))
        return false;
    written = _snwprintf(command, sizeof(command) / sizeof(command[0]) - 1,
                         L"\"%s\" \"%%1\"", executable);
    if (written < 0 || (size_t)written >= sizeof(command) /
                       sizeof(command[0]) - 1)
        return false;
    command[written] = 0;
    written = _snwprintf(icon, sizeof(icon) / sizeof(icon[0]) - 1,
                         L"\"%s\",1", executable);
    if (written < 0 || (size_t)written >= sizeof(icon) /
                       sizeof(icon[0]) - 1)
        return false;
    icon[written] = 0;

    if (!write_user_class_value(L"Software\\Classes\\.zhapp", 0,
                                L"zhapp.file") ||
        !write_user_class_value(L"Software\\Classes\\.happ", 0,
                                L"zhapp.html") ||
        !write_user_class_value(L"Software\\Classes\\zhapp.file", 0,
                                L"zhapp application") ||
        !write_user_class_value(L"Software\\Classes\\zhapp.file\\DefaultIcon",
                                0, icon) ||
        !write_user_class_value(L"Software\\Classes\\zhapp.file\\shell\\open\\command",
                                0, command) ||
        !write_user_class_value(L"Software\\Classes\\zhapp.html", 0,
                                L"zhapp HTML application") ||
        !write_user_class_value(L"Software\\Classes\\zhapp.html\\DefaultIcon",
                                0, icon) ||
        !write_user_class_value(L"Software\\Classes\\zhapp.html\\shell\\open\\command",
                                0, command))
        return false;
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, 0, 0);
    return true;
}

static bool parse_unsigned(const wchar_t *value, DWORD *result);
static bool save_global_launcher_settings(const LauncherSettings *settings);
static bool register_zhapp_file_associations();
static bool query_own_version(DWORD *majorOut, DWORD *minorOut,
                              wchar_t *buildOut, size_t buildCapacity);

struct LauncherDialogContext
{
    Options *options;
    bool accepted;

    LauncherDialogContext() : options(0), accepted(false) {}
};

static void format_launcher_title(wchar_t *buffer, size_t capacity)
{
    DWORD major = 0;
    DWORD minor = 0;
    wchar_t build[32];
    build[0] = 0;
    if (!buffer || capacity < 2)
        return;
    query_own_version(&major, &minor, build, sizeof(build) / sizeof(build[0]));
#ifdef ZHAPP_FILE_MANAGER
    _snwprintf(buffer, capacity - 1,
               L"zhapp configuration - v%lu.%lu (build %s, FM)",
               (unsigned long)major, (unsigned long)minor,
               build[0] ? build : L"0");
#else
    _snwprintf(buffer, capacity - 1,
               L"zhapp configuration - v%lu.%lu (build %s)",
               (unsigned long)major, (unsigned long)minor,
               build[0] ? build : L"0");
#endif
    buffer[capacity - 1] = 0;
}

static void launcher_update_dialog_state(HWND window)
{
    int browser = (int)SendDlgItemMessageW(window, ID_LAUNCHER_BROWSER,
                                           CB_GETCURSEL, 0, 0);
    bool allowApp = browser != BROWSER_DEFAULT;
    bool allowBrowser = browser != BROWSER_TABLESS;
    bool allowSize = browser != BROWSER_DEFAULT;
    bool explicitSize;
    if (!allowApp)
    {
        CheckDlgButton(window, ID_LAUNCHER_PRESENTATION_APP, BST_UNCHECKED);
        CheckDlgButton(window, ID_LAUNCHER_PRESENTATION_BROWSER, BST_CHECKED);
    }
    else if (!allowBrowser)
    {
        CheckDlgButton(window, ID_LAUNCHER_PRESENTATION_APP, BST_CHECKED);
        CheckDlgButton(window, ID_LAUNCHER_PRESENTATION_BROWSER, BST_UNCHECKED);
    }
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_PRESENTATION_APP), allowApp);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_PRESENTATION_APP_DESC),
                 allowApp);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_PRESENTATION_BROWSER),
                 allowBrowser);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_PRESENTATION_BROWSER_DESC),
                 allowBrowser);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_WINDOW_MAXIMIZED), allowSize);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_WINDOW_FULLSCREEN), allowSize);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_WINDOW_EXPLICIT), allowSize);
    explicitSize = allowSize &&
                   IsDlgButtonChecked(window, ID_LAUNCHER_WINDOW_EXPLICIT) ==
                       BST_CHECKED;
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_WIDTH_LABEL), explicitSize);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_WIDTH), explicitSize);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_HEIGHT_LABEL), explicitSize);
    EnableWindow(GetDlgItem(window, ID_LAUNCHER_HEIGHT), explicitSize);
}

static bool launcher_read_dialog(HWND window, Options *options)
{
    wchar_t widthText[32];
    wchar_t heightText[32];
    DWORD width;
    DWORD height;
    int browser;
    int presentation;
    int windowMode;
    if (!options)
        return false;
    browser = (int)SendDlgItemMessageW(window, ID_LAUNCHER_BROWSER,
                                       CB_GETCURSEL, 0, 0);
    presentation = IsDlgButtonChecked(window, ID_LAUNCHER_PRESENTATION_BROWSER) ==
                  BST_CHECKED ? PRESENTATION_BROWSER : PRESENTATION_APP;
    if (IsDlgButtonChecked(window, ID_LAUNCHER_WINDOW_MAXIMIZED) == BST_CHECKED)
        windowMode = WINDOW_MAXIMIZED;
    else if (IsDlgButtonChecked(window, ID_LAUNCHER_WINDOW_FULLSCREEN) == BST_CHECKED)
        windowMode = WINDOW_FULLSCREEN;
    else
        windowMode = WINDOW_EXPLICIT;
    if (browser < BROWSER_AUTOMATIC || browser > BROWSER_TABLESS ||
        presentation < PRESENTATION_APP || presentation > PRESENTATION_BROWSER ||
        windowMode < WINDOW_EXPLICIT || windowMode > WINDOW_FULLSCREEN)
        return false;
    GetDlgItemTextW(window, ID_LAUNCHER_WIDTH, widthText,
                    sizeof(widthText) / sizeof(widthText[0]));
    GetDlgItemTextW(window, ID_LAUNCHER_HEIGHT, heightText,
                    sizeof(heightText) / sizeof(heightText[0]));
    if (!parse_unsigned(widthText, &width) || !parse_unsigned(heightText, &height) ||
        width == 0 || height == 0 || width > 10000 || height > 10000)
        return false;
    options->launcher.browser = browser;
    options->launcher.presentation = presentation;
    options->launcher.window = windowMode;
    options->launcher.width = (int)width;
    options->launcher.height = (int)height;
    return true;
}

static INT_PTR CALLBACK launcher_dialog_proc(HWND window, UINT message,
                                             WPARAM wParam, LPARAM lParam)
{
    LauncherDialogContext *context =
        (LauncherDialogContext *)GetWindowLongPtrW(window, DWLP_USER);
    if (message == WM_INITDIALOG)
    {
        wchar_t title[128];
        int browser;
        int presentation;
        int windowMode;
        context = (LauncherDialogContext *)lParam;
        SetWindowLongPtrW(window, DWLP_USER, (LONG_PTR)context);
        format_launcher_title(title, sizeof(title) / sizeof(title[0]));
        SetWindowTextW(window, title);
        SendDlgItemMessageW(
            window, ID_LAUNCHER_BROWSER, CB_ADDSTRING, 0,
            (LPARAM)L"Automatic (uses Microsoft Edge if installed, otherwise Google Chrome)");
        SendDlgItemMessageW(
            window, ID_LAUNCHER_BROWSER, CB_ADDSTRING, 0,
            (LPARAM)L"Microsoft Edge (supports both windowing modes)");
        SendDlgItemMessageW(
            window, ID_LAUNCHER_BROWSER, CB_ADDSTRING, 0,
            (LPARAM)L"Google Chrome (supports both windowing modes)");
        SendDlgItemMessageW(
            window, ID_LAUNCHER_BROWSER, CB_ADDSTRING, 0,
            (LPARAM)L"System default (your Windows browser; Browser window only, ignores size)");
        SendDlgItemMessageW(
            window, ID_LAUNCHER_BROWSER, CB_ADDSTRING, 0,
            (LPARAM)L"Tabless (tabless.exe beside zhapp.exe; Desktop window only)");
        browser = context->options->launcher.browser;
        presentation = context->options->launcher.presentation;
        windowMode = context->options->launcher.window;
        SendDlgItemMessageW(window, ID_LAUNCHER_BROWSER, CB_SETCURSEL,
                            browser, 0);
        CheckDlgButton(window, ID_LAUNCHER_PRESENTATION_APP,
                       presentation == PRESENTATION_APP ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, ID_LAUNCHER_PRESENTATION_BROWSER,
                       presentation == PRESENTATION_BROWSER ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, ID_LAUNCHER_WINDOW_EXPLICIT,
                       windowMode == WINDOW_EXPLICIT ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, ID_LAUNCHER_WINDOW_MAXIMIZED,
                       windowMode == WINDOW_MAXIMIZED ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(window, ID_LAUNCHER_WINDOW_FULLSCREEN,
                       windowMode == WINDOW_FULLSCREEN ? BST_CHECKED : BST_UNCHECKED);
        SetDlgItemInt(window, ID_LAUNCHER_WIDTH,
                      (UINT)context->options->launcher.width, FALSE);
        SetDlgItemInt(window, ID_LAUNCHER_HEIGHT,
                      (UINT)context->options->launcher.height, FALSE);
        launcher_update_dialog_state(window);
        return TRUE;
    }
    if (!context)
        return FALSE;
    if (message == WM_COMMAND)
    {
        WORD id = LOWORD(wParam);
        if (id == ID_LAUNCHER_BROWSER && HIWORD(wParam) == CBN_SELCHANGE)
        {
            launcher_update_dialog_state(window);
            return TRUE;
        }
        if ((id == ID_LAUNCHER_WINDOW_EXPLICIT ||
             id == ID_LAUNCHER_WINDOW_MAXIMIZED ||
             id == ID_LAUNCHER_WINDOW_FULLSCREEN) &&
            HIWORD(wParam) == BN_CLICKED)
        {
            launcher_update_dialog_state(window);
            return TRUE;
        }
        if (id == ID_LAUNCHER_REGISTER && HIWORD(wParam) == BN_CLICKED)
        {
            if (MessageBoxW(window,
                            L"Register .zhapp and .happ so double-clicking them "
                            L"opens them with this copy of zhapp?",
                            L"zhapp", MB_YESNO | MB_ICONQUESTION) == IDYES)
            {
                if (register_zhapp_file_associations())
                    MessageBoxW(window, L".zhapp and .happ are now registered for this user.",
                                L"zhapp", MB_OK | MB_ICONINFORMATION);
                else
                    MessageBoxW(window, L"Could not register the .zhapp and .happ file types.",
                                L"zhapp", MB_OK | MB_ICONERROR);
            }
            return TRUE;
        }
        if (id == ID_LAUNCHER_SAVE || id == ID_LAUNCHER_OPEN)
        {
            if (!launcher_read_dialog(window, context->options))
            {
                MessageBoxW(window, L"Enter positive width and height values.",
                            L"zhapp", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            if (id == ID_LAUNCHER_SAVE)
            {
                if (!save_global_launcher_settings(&context->options->launcher))
                    MessageBoxW(window, L"Could not save launcher settings.",
                                L"zhapp", MB_OK | MB_ICONERROR);
                else
                    MessageBoxW(window, L"Launcher defaults saved.", L"zhapp",
                                MB_OK | MB_ICONINFORMATION);
                return TRUE;
            }
            if (!choose_content(window, context->options->contentPath,
                                sizeof(context->options->contentPath) /
                                sizeof(context->options->contentPath[0])))
                return TRUE;
            context->options->hasContent = true;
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

static bool show_launcher_config(Options *options, HINSTANCE instance)
{
    LauncherDialogContext context;
    context.options = options;
    DialogBoxParamW(instance, MAKEINTRESOURCEW(IDD_LAUNCHER_CONFIG), 0,
                    launcher_dialog_proc, (LPARAM)&context);
    return context.accepted;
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

static bool parse_unsigned(const wchar_t *value, DWORD *result);

static bool launcher_settings_path(wchar_t *path, size_t capacity)
{
    wchar_t root[MAX_PATH * 4];
    size_t length;
    if (!path || capacity < 2 ||
        SHGetFolderPathW(0, CSIDL_LOCAL_APPDATA, 0, SHGFP_TYPE_CURRENT,
                         root) != S_OK)
        return false;
    length = wcslen(root);
    if (length + 1 + wcslen(LAUNCHER_SETTINGS_DIRECTORY) + 1 +
        wcslen(LAUNCHER_SETTINGS_FILE) + 1 > capacity)
        return false;
    wcscpy(path, root);
    if (length && path[length - 1] != L'\\')
        wcscat(path, L"\\");
    wcscat(path, LAUNCHER_SETTINGS_DIRECTORY);
    wcscat(path, L"\\");
    wcscat(path, LAUNCHER_SETTINGS_FILE);
    return true;
}

static bool launcher_settings_directory(wchar_t *path, size_t capacity)
{
    if (!launcher_settings_path(path, capacity))
        return false;
    {
        wchar_t *slash = wcsrchr(path, L'\\');
        if (!slash)
            return false;
        *slash = 0;
    }
    return true;
}

static int launcher_browser_value(LPCWSTR value, int fallback)
{
    if (!value)
        return fallback;
    if (_wcsicmp(value, L"automatic") == 0)
        return BROWSER_AUTOMATIC;
    if (_wcsicmp(value, L"edge") == 0)
        return BROWSER_EDGE;
    if (_wcsicmp(value, L"chrome") == 0)
        return BROWSER_CHROME;
    if (_wcsicmp(value, L"default") == 0)
        return BROWSER_DEFAULT;
    if (_wcsicmp(value, L"tabless") == 0)
        return BROWSER_TABLESS;
    return fallback;
}

static int launcher_presentation_value(LPCWSTR value, int fallback)
{
    if (!value)
        return fallback;
    if (_wcsicmp(value, L"app") == 0)
        return PRESENTATION_APP;
    if (_wcsicmp(value, L"browser") == 0)
        return PRESENTATION_BROWSER;
    return fallback;
}

static bool launcher_window_size(LPCWSTR value, int *width, int *height)
{
    wchar_t *separator;
    wchar_t left[16];
    size_t length;
    DWORD parsedWidth;
    DWORD parsedHeight;
    if (!value || !*value || !width || !height)
        return false;
    separator = wcschr((wchar_t *)value, L'x');
    if (!separator)
        separator = wcschr((wchar_t *)value, L'X');
    if (!separator || separator == value || !separator[1])
        return false;
    length = (size_t)(separator - value);
    if (length >= sizeof(left) / sizeof(left[0]))
        return false;
    CopyMemory(left, value, length * sizeof(wchar_t));
    left[length] = 0;
    if (!parse_unsigned(left, &parsedWidth) ||
        !parse_unsigned(separator + 1, &parsedHeight) ||
        parsedWidth == 0 || parsedHeight == 0 ||
        parsedWidth > 10000 || parsedHeight > 10000)
        return false;
    *width = (int)parsedWidth;
    *height = (int)parsedHeight;
    return true;
}

static void load_global_launcher_settings(LauncherSettings *settings)
{
    wchar_t path[MAX_PATH * 4];
    wchar_t value[64];
    DWORD parsed;
    if (!settings || !launcher_settings_path(path, sizeof(path) / sizeof(path[0])))
        return;
    GetPrivateProfileStringW(L"launcher", L"browser", L"",
                             value, sizeof(value) / sizeof(value[0]), path);
    settings->browser = launcher_browser_value(value, settings->browser);
    GetPrivateProfileStringW(L"launcher", L"presentation", L"",
                             value, sizeof(value) / sizeof(value[0]), path);
    settings->presentation = launcher_presentation_value(value,
                                                         settings->presentation);
    GetPrivateProfileStringW(L"launcher", L"window", L"",
                             value, sizeof(value) / sizeof(value[0]), path);
    if (_wcsicmp(value, L"maximized") == 0)
        settings->window = WINDOW_MAXIMIZED;
    else if (_wcsicmp(value, L"fullscreen") == 0)
        settings->window = WINDOW_FULLSCREEN;
    else if (_wcsicmp(value, L"explicit") == 0)
        settings->window = WINDOW_EXPLICIT;
    GetPrivateProfileStringW(L"launcher", L"width", L"",
                             value, sizeof(value) / sizeof(value[0]), path);
    if (parse_unsigned(value, &parsed) && parsed > 0 && parsed <= 10000)
        settings->width = (int)parsed;
    GetPrivateProfileStringW(L"launcher", L"height", L"",
                             value, sizeof(value) / sizeof(value[0]), path);
    if (parse_unsigned(value, &parsed) && parsed > 0 && parsed <= 10000)
        settings->height = (int)parsed;
}

static bool save_global_launcher_settings(const LauncherSettings *settings)
{
    wchar_t path[MAX_PATH * 4];
    wchar_t directory[MAX_PATH * 4];
    wchar_t size[32];
    LPCWSTR browser;
    LPCWSTR presentation;
    LPCWSTR window;
    if (!settings || !launcher_settings_path(path, sizeof(path) / sizeof(path[0])) ||
        !launcher_settings_directory(directory, sizeof(directory) / sizeof(directory[0])))
        return false;
    CreateDirectoryW(directory, 0);
    browser = settings->browser == BROWSER_EDGE ? L"edge" :
              settings->browser == BROWSER_CHROME ? L"chrome" :
              settings->browser == BROWSER_DEFAULT ? L"default" :
              settings->browser == BROWSER_TABLESS ? L"tabless" : L"automatic";
    presentation = settings->presentation == PRESENTATION_BROWSER ?
                   L"browser" : L"app";
    window = settings->window == WINDOW_MAXIMIZED ? L"maximized" :
             settings->window == WINDOW_FULLSCREEN ? L"fullscreen" : L"explicit";
    if (!WritePrivateProfileStringW(L"launcher", L"browser", browser, path) ||
        !WritePrivateProfileStringW(L"launcher", L"presentation", presentation, path) ||
        !WritePrivateProfileStringW(L"launcher", L"window", window, path))
        return false;
    _snwprintf(size, sizeof(size) / sizeof(size[0]) - 1, L"%d", settings->width);
    size[sizeof(size) / sizeof(size[0]) - 1] = 0;
    if (!WritePrivateProfileStringW(L"launcher", L"width", size, path))
        return false;
    _snwprintf(size, sizeof(size) / sizeof(size[0]) - 1, L"%d", settings->height);
    size[sizeof(size) / sizeof(size[0]) - 1] = 0;
    return WritePrivateProfileStringW(L"launcher", L"height", size, path) != FALSE;
}

/* --allow SPEC: strict three-slot capability policy (read, write, exec
   as the letter or -), e.g. r-x. Exact: no implication, so a run names
   every capability it needs. In base builds x parses but grants nothing,
   since no base route requires exec. */
static bool parse_allow_spec(LPCWSTR value, Options *options)
{
    unsigned long access = 0;
    if (!value || !options || wcslen(value) != 3)
        return false;
    if (value[0] == L'r')
        access |= ZhappFsGateway::PermissionRead;
    else if (value[0] != L'-')
        return false;
    if (value[1] == L'w')
        access |= ZhappFsGateway::PermissionWrite;
    else if (value[1] != L'-')
        return false;
    if (value[2] == L'x')
        access |= ZhappFsGateway::PermissionExec;
    else if (value[2] != L'-')
        return false;
    options->allowAccess = access;
    options->hasAllowSpec = true;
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

static void apply_manifest_window(Options *options,
                                  const PermissionManifest *manifest)
{
    if (!options || !manifest || !manifest->hasWindow || options->windowOverride)
        return;
    options->launcher.window = manifest->window;
    if (manifest->window == WINDOW_EXPLICIT && manifest->width > 0 &&
        manifest->height > 0)
    {
        options->launcher.width = manifest->width;
        options->launcher.height = manifest->height;
    }
}

/* Console output for a GUI-subsystem exe.  When launched from a console,
   AttachConsole borrows it; output starts with \r so the first line paints
   over cmd's already-printed prompt, and ends with a <current-dir>> fake
   prompt the user can type after.  No trailing newline: cmd's pending read
   echoes input after our guess.  Redirected to a file or pipe, the text is
   written out as UTF-8 instead.  Double-clicked (no parent console) falls
   back to MessageBoxW. */
static bool console_handle(HANDLE *handle, bool *redirected)
{
    DWORD mode;
    if (!AttachConsole(ATTACH_PARENT_PROCESS))
        return false;
    *handle = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!*handle || *handle == INVALID_HANDLE_VALUE)
    {
        FreeConsole();
        return false;
    }
    *redirected = !GetConsoleMode(*handle, &mode);
    return true;
}

static void console_end(HANDLE handle)
{
    wchar_t prompt[MAX_PATH * 4];
    DWORD length = GetCurrentDirectoryW(sizeof(prompt) / sizeof(prompt[0]) - 2,
                                       prompt);
    DWORD written = 0;
    if (length > 0 &&
        length < sizeof(prompt) / sizeof(prompt[0]) - 2)
    {
        prompt[length] = L'>';
        WriteConsoleW(handle, prompt, length + 1, &written, NULL);
    }
    FreeConsole();
}

static void show_console_text(LPCWSTR text)
{
    HANDLE handle;
    bool redirected = false;
    DWORD written = 0;
    if (!console_handle(&handle, &redirected))
    {
        MessageBoxW(0, text, L"zhapp", MB_OK | MB_ICONINFORMATION);
        return;
    }
    if (redirected)
    {
        char utf8[4096];
        DWORD bytes;
        if (wide_to_utf8_text(text, utf8, sizeof(utf8)))
        {
            bytes = (DWORD)strlen(utf8);
            WriteFile(handle, utf8, bytes, &written, NULL);
            if (bytes && utf8[bytes - 1] != '\n')
                WriteFile(handle, "\r\n", 2, &written, NULL);
        }
        FreeConsole();
        return;
    }
    Sleep(150);
    WriteConsoleW(handle, L"\r", 1, &written, NULL);
    WriteConsoleW(handle, text, lstrlenW(text), &written, NULL);
    {
        size_t length = lstrlenW(text);
        if (written && length && text[length - 1] != L'\n')
            WriteConsoleW(handle, L"\r\n", 2, &written, NULL);
    }
    console_end(handle);
}

static bool query_version_resource(WORD language, WORD codepage,
                                   LPCWSTR name, wchar_t *buffer,
                                   size_t capacity)
{
    wchar_t path[MAX_PATH * 4];
    DWORD size;
    BYTE *info;
    wchar_t subBlock[128];
    LPVOID value;
    UINT valueLength;
    bool ok = false;
    if (!buffer || capacity < 2)
        return false;
    buffer[0] = 0;
    if (!GetModuleFileNameW(0, path, sizeof(path) / sizeof(path[0])))
        return false;
    size = GetFileVersionInfoSizeW(path, 0);
    if (!size)
        return false;
    info = (BYTE *)HeapAlloc(GetProcessHeap(), 0, size);
    if (!info)
        return false;
    _snwprintf(subBlock, sizeof(subBlock) / sizeof(subBlock[0]) - 1,
               L"\\StringFileInfo\\%04x%04x\\%s", language, codepage, name);
    subBlock[sizeof(subBlock) / sizeof(subBlock[0]) - 1] = 0;
    if (GetFileVersionInfoW(path, 0, size, info) &&
        VerQueryValueW(info, subBlock, &value, &valueLength) && value &&
        valueLength)
    {
        if (copy_wide(buffer, capacity, (LPCWSTR)value))
            ok = true;
    }
    HeapFree(GetProcessHeap(), 0, info);
    return ok;
}

static bool query_own_version(DWORD *majorOut, DWORD *minorOut,
                              wchar_t *buildOut, size_t buildCapacity)
{
    wchar_t path[MAX_PATH * 4];
    DWORD size;
    BYTE *info;
    VS_FIXEDFILEINFO *fixed;
    UINT fixedLength;
    bool ok = false;
    if (majorOut)
        *majorOut = 0;
    if (minorOut)
        *minorOut = 0;
    if (buildOut && buildCapacity)
        buildOut[0] = 0;
    if (!GetModuleFileNameW(0, path, sizeof(path) / sizeof(path[0])))
        return false;
    size = GetFileVersionInfoSizeW(path, 0);
    if (!size)
        return false;
    info = (BYTE *)HeapAlloc(GetProcessHeap(), 0, size);
    if (!info)
        return false;
    if (GetFileVersionInfoW(path, 0, size, info) &&
        VerQueryValueW(info, L"\\", (LPVOID *)&fixed, &fixedLength) &&
        fixed && fixedLength >= sizeof(VS_FIXEDFILEINFO) &&
        fixed->dwSignature == 0xFEEF04BD)
    {
        if (majorOut)
            *majorOut = HIWORD(fixed->dwFileVersionMS);
        if (minorOut)
            *minorOut = LOWORD(fixed->dwFileVersionMS);
        ok = true;
    }
    if (buildOut && buildCapacity)
    {
        /* The build count lives beside the version in zhapp.rc's
           StringFileInfo table; codepage is 1200 (Unicode). */
        if (query_version_resource(0x0409, 1200, L"BuildCount", buildOut,
                                   buildCapacity))
            ok = true;
    }
    HeapFree(GetProcessHeap(), 0, info);
    return ok;
}

static void format_version_line(wchar_t *buffer, size_t capacity)
{
    DWORD major = 0;
    DWORD minor = 0;
    wchar_t build[32];
    build[0] = 0;
    if (!buffer || capacity < 2)
        return;
    query_own_version(&major, &minor, build, sizeof(build) / sizeof(build[0]));
#ifdef ZHAPP_FILE_MANAGER
    _snwprintf(buffer, capacity - 1, L"zhapp %lu.%lu (build %s, FM)",
               (unsigned long)major, (unsigned long)minor,
               build[0] ? build : L"0");
#else
    _snwprintf(buffer, capacity - 1, L"zhapp %lu.%lu (build %s)",
               (unsigned long)major, (unsigned long)minor,
               build[0] ? build : L"0");
#endif
    buffer[capacity - 1] = 0;
}

static void show_usage(void)
{
    wchar_t text[2048];
    wchar_t version[128];
    format_version_line(version, sizeof(version) / sizeof(version[0]));
    _snwprintf(text, sizeof(text) / sizeof(text[0]) - 1,
               L"%s\n"
               L"Usage: zhapp.exe [content.zhapp|content.zip|page.happ|page.html|page.htm] [options]\n"
               L"       With no content, tries NAME.zhapp then NAME.happ beside the executable.\n\n"
               L"Options: --browser automatic|edge|chrome|default|tabless\n"
               L"         --presentation app|browser --window explicit|maximized|fullscreen\n"
               L"         --window-size WIDTHxHEIGHT --no-browser --port N\n"
               L"         --ready-file PATH --idle-timeout SECONDS --resume-token TOKEN\n"
               L"         --allow SPEC (capability slots r, w, x as letter or -)\n"
               L"         -- APPLICATION_ARGUMENTS...",
               version);
    text[sizeof(text) / sizeof(text[0]) - 1] = 0;
    show_console_text(text);
}

static void show_version(void)
{
    wchar_t version[128];
    format_version_line(version, sizeof(version) / sizeof(version[0]));
    show_console_text(version);
}

static bool is_help_argument(LPCWSTR argument)
{
    return wcscmp(argument, L"-h") == 0 ||
           wcscmp(argument, L"-?") == 0 ||
           wcscmp(argument, L"--help") == 0 ||
           wcscmp(argument, L"-help") == 0 ||
           wcscmp(argument, L"/?") == 0 ||
           wcscmp(argument, L"/h") == 0 ||
           wcscmp(argument, L"/help") == 0;
}

static bool is_version_argument(LPCWSTR argument)
{
    return wcscmp(argument, L"--version") == 0 ||
           wcscmp(argument, L"-V") == 0 ||
           wcscmp(argument, L"/version") == 0;
}

static bool parse_options(Options *options)
{
    int count;
    int i;
    bool applicationArgumentMode = false;
    LPWSTR *arguments = CommandLineToArgvW(GetCommandLineW(), &count);
    if (!arguments)
        return false;

    load_global_launcher_settings(&options->launcher);

    for (i = 1; i < count; ++i)
    {
        LPCWSTR argument = arguments[i];
        if (applicationArgumentMode)
        {
            options->applicationArguments.push_back(std::wstring(argument));
        }
        else if (wcscmp(argument, L"--") == 0)
        {
            if (!options->hasContent && !options->showHelp &&
                !options->showVersion)
            {
                LocalFree(arguments);
                return false;
            }
            applicationArgumentMode = true;
        }
        else if (is_help_argument(argument))
        {
            options->showHelp = true;
        }
        else if (is_version_argument(argument))
        {
            options->showVersion = true;
        }
        else if (wcscmp(argument, L"--app-arg") == 0 && i + 1 < count)
        {
            options->applicationArguments.push_back(
                std::wstring(arguments[++i]));
        }
        else if (wcscmp(argument, L"--no-browser") == 0)
        {
            options->noBrowser = true;
        }
        else if (wcscmp(argument, L"--allow") == 0 && i + 1 < count)
        {
            if (!parse_allow_spec(arguments[++i], options))
            {
                LocalFree(arguments);
                return false;
            }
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
        else if (wcscmp(argument, L"--browser") == 0 && i + 1 < count)
        {
            int browser = launcher_browser_value(arguments[++i], -1);
            if (browser < 0)
            {
                LocalFree(arguments);
                return false;
            }
            options->launcher.browser = browser;
            options->browserOverride = true;
        }
        else if (wcscmp(argument, L"--presentation") == 0 && i + 1 < count)
        {
            int presentation = launcher_presentation_value(arguments[++i], -1);
            if (presentation < 0)
            {
                LocalFree(arguments);
                return false;
            }
            options->launcher.presentation = presentation;
            options->presentationOverride = true;
        }
        else if (wcscmp(argument, L"--window") == 0 && i + 1 < count)
        {
            LPCWSTR value = arguments[++i];
            int width;
            int height;
            if (_wcsicmp(value, L"maximized") == 0)
                options->launcher.window = WINDOW_MAXIMIZED;
            else if (_wcsicmp(value, L"fullscreen") == 0)
                options->launcher.window = WINDOW_FULLSCREEN;
            else if (_wcsicmp(value, L"explicit") == 0)
                options->launcher.window = WINDOW_EXPLICIT;
            else if (launcher_window_size(value, &width, &height))
            {
                options->launcher.window = WINDOW_EXPLICIT;
                options->launcher.width = width;
                options->launcher.height = height;
                options->windowSizeOverride = true;
            }
            else
            {
                LocalFree(arguments);
                return false;
            }
            options->windowOverride = true;
        }
        else if (wcscmp(argument, L"--window-size") == 0 && i + 1 < count)
        {
            int width;
            int height;
            if (!launcher_window_size(arguments[++i], &width, &height))
            {
                LocalFree(arguments);
                return false;
            }
            options->launcher.window = WINDOW_EXPLICIT;
            options->launcher.width = width;
            options->launcher.height = height;
            options->windowSizeOverride = true;
            options->windowOverride = true;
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
        else if (options->hasContent && argument[0] != L'-')
        {
            /* A trailing bare positional argument is accepted for Windows
               file-association commands such as "zhapp.exe" "editor.zhapp"
               "%1".  Use -- when an application argument begins with '-'. */
            options->applicationArguments.push_back(std::wstring(argument));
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
    wchar_t version[128];
    wchar_t root[512];
    wchar_t index[512];
    format_version_line(version, sizeof(version) / sizeof(version[0]));
    if (app->server.IsSingleFile())
    {
        _snwprintf(text, sizeof(text) / sizeof(text[0]) - 1,
                   L"Version: %s\nHTML file: %s\nURL: %S\nIdle timeout: %lu minutes",
                   version, file_name_only(app->server.ArchivePath()),
                   app->server.Url(),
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
               L"Version: %s\nArchive: %s\nURL: %S\nRoot inside archive: %s\n"
               L"Selected index: %s\nIdle timeout: %lu minutes",
               version, file_name_only(app->server.ArchivePath()),
               app->server.Url(),
               root[0] ? root : L"(archive root)",
               index[0] ? index : L"(directory listings)",
               (unsigned long)(app->options.idleSeconds / 60));
    text[sizeof(text) / sizeof(text[0]) - 1] = 0;
    MessageBoxW(app->window, text, L"zhapp", MB_OK | MB_ICONINFORMATION);
}

static bool build_launch_url(AppState *app, char *buffer, size_t capacity);
static void arm_window_watch(AppState *app);

static bool append_url_encoded(char *buffer, size_t capacity, size_t *used,
                               const char *value)
{
    static const char HEX[] = "0123456789ABCDEF";
    const unsigned char *cursor;
    if (!buffer || !used || !value || *used >= capacity)
        return false;
    for (cursor = (const unsigned char *)value; *cursor; ++cursor)
    {
        unsigned char ch = *cursor;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
            ch == '.' || ch == '~')
        {
            if (*used + 1 >= capacity)
                return false;
            buffer[(*used)++] = (char)ch;
        }
        else
        {
            if (*used + 3 >= capacity)
                return false;
            buffer[(*used)++] = '%';
            buffer[(*used)++] = HEX[ch >> 4];
            buffer[(*used)++] = HEX[ch & 15];
        }
    }
    buffer[*used] = 0;
    return true;
}

static bool browser_file_candidate(LPCWSTR root, LPCWSTR relative,
                                   wchar_t *result, size_t capacity)
{
    size_t rootLength;
    size_t relativeLength;
    if (!root || !relative || !result)
        return false;
    rootLength = wcslen(root);
    relativeLength = wcslen(relative);
    if (!rootLength || rootLength + relativeLength + 2 > capacity)
        return false;
    wcscpy(result, root);
    if (result[rootLength - 1] != L'\\')
        wcscat(result, L"\\");
    wcscat(result, relative);
    return GetFileAttributesW(result) != INVALID_FILE_ATTRIBUTES &&
           !(GetFileAttributesW(result) & FILE_ATTRIBUTE_DIRECTORY);
}

static bool find_browser_executable(int browser, wchar_t *result,
                                    size_t capacity)
{
    wchar_t root[MAX_PATH * 4];
    DWORD length;
    const wchar_t *name;
    const wchar_t *relative;
    if (!result || capacity < 2)
        return false;
    if (browser == BROWSER_TABLESS)
    {
        /* tabless.exe is expected beside zhapp.exe; no other search. */
        wchar_t *slash;
        length = GetModuleFileNameW(0, root, sizeof(root) / sizeof(root[0]));
        if (!length || length >= sizeof(root) / sizeof(root[0]))
            return false;
        slash = wcsrchr(root, L'\\');
        if (!slash)
            return false;
        slash[1] = 0;
        return browser_file_candidate(root, L"tabless.exe", result, capacity);
    }
    if (browser == BROWSER_EDGE)
    {
        name = L"msedge.exe";
        relative = L"Microsoft\\Edge\\Application\\msedge.exe";
    }
    else if (browser == BROWSER_CHROME)
    {
        name = L"chrome.exe";
        relative = L"Google\\Chrome\\Application\\chrome.exe";
    }
    else
        return false;
    if (SearchPathW(0, name, 0, (DWORD)capacity, result, 0) != 0)
        return true;
    length = GetEnvironmentVariableW(L"ProgramFiles", root,
                                     sizeof(root) / sizeof(root[0]));
    if (length && length < sizeof(root) / sizeof(root[0]) &&
        browser_file_candidate(root, relative, result, capacity))
        return true;
    length = GetEnvironmentVariableW(L"ProgramFiles(x86)", root,
                                     sizeof(root) / sizeof(root[0]));
    if (length && length < sizeof(root) / sizeof(root[0]) &&
        browser_file_candidate(root, relative, result, capacity))
        return true;
    length = GetEnvironmentVariableW(L"LOCALAPPDATA", root,
                                     sizeof(root) / sizeof(root[0]));
    if (length && length < sizeof(root) / sizeof(root[0]) &&
        browser_file_candidate(root, relative, result, capacity))
        return true;
    return false;
}

static bool browser_command_line(LPCWSTR executable, LPCWSTR url,
                                 const LauncherSettings *settings,
                                 wchar_t *commandLine, size_t capacity)
{
    int written;
    if (!executable || !url || !settings || !commandLine || capacity < 32)
        return false;
    if (settings->presentation == PRESENTATION_APP &&
        settings->window == WINDOW_MAXIMIZED)
        written = _snwprintf(commandLine, capacity - 1,
                             L"\"%s\" --app=\"%s\" --start-maximized",
                             executable, url);
    else if (settings->presentation == PRESENTATION_APP &&
             settings->window == WINDOW_FULLSCREEN)
        written = _snwprintf(commandLine, capacity - 1,
                             L"\"%s\" --app=\"%s\" --start-fullscreen",
                             executable, url);
    else if (settings->presentation == PRESENTATION_APP)
        written = _snwprintf(commandLine, capacity - 1,
                             L"\"%s\" --app=\"%s\" --window-size=%d,%d",
                             executable, url, settings->width,
                             settings->height);
    else if (settings->window == WINDOW_MAXIMIZED)
        written = _snwprintf(commandLine, capacity - 1,
                             L"\"%s\" \"%s\" --start-maximized",
                             executable, url);
    else if (settings->window == WINDOW_FULLSCREEN)
        written = _snwprintf(commandLine, capacity - 1,
                             L"\"%s\" \"%s\" --start-fullscreen",
                             executable, url);
    else
        written = _snwprintf(commandLine, capacity - 1,
                             L"\"%s\" \"%s\" --window-size=%d,%d",
                             executable, url, settings->width,
                             settings->height);
    if (written < 0 || (size_t)written >= capacity - 1)
        return false;
    commandLine[written] = 0;
    return true;
}

static bool launch_browser_process(AppState *app, LPCWSTR executable,
                                   LPCWSTR url)
{
    wchar_t commandLine[16384];
    STARTUPINFOW startup;
    PROCESS_INFORMATION process;
    ZeroMemory(&startup, sizeof(startup));
    ZeroMemory(&process, sizeof(process));
    startup.cb = sizeof(startup);
    if (!browser_command_line(executable, url, &app->options.launcher,
                              commandLine, sizeof(commandLine) /
                              sizeof(commandLine[0])) ||
        !CreateProcessW(0, commandLine, 0, 0, FALSE, 0, 0, 0, &startup,
                        &process))
        return false;
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

static bool open_browser(AppState *app)
{
    char urlUtf8[MAX_LAUNCH_URL];
    wchar_t url[MAX_LAUNCH_URL];
    wchar_t executable[MAX_PATH * 4];
    int browser;
    if (!build_launch_url(app, urlUtf8, sizeof(urlUtf8)) ||
        !utf8_to_wide_text(urlUtf8, url, sizeof(url) / sizeof(url[0])))
        return false;
    browser = app->options.launcher.browser;
    if (app->options.launcher.presentation == PRESENTATION_BROWSER &&
        browser == BROWSER_DEFAULT)
    {
        return (INT_PTR)ShellExecuteW(app->window, L"open", url, 0, 0,
                                      SW_SHOWNORMAL) > 32;
    }
    if (browser == BROWSER_AUTOMATIC)
    {
        if (find_browser_executable(BROWSER_EDGE, executable,
                                    sizeof(executable) / sizeof(executable[0])))
            browser = BROWSER_EDGE;
        else if (find_browser_executable(BROWSER_CHROME, executable,
                                         sizeof(executable) /
                                         sizeof(executable[0])))
            browser = BROWSER_CHROME;
        else
            return false;
    }
    else if (!find_browser_executable(browser, executable,
                                      sizeof(executable) / sizeof(executable[0])))
        return false;
    /* tabless only understands --app=, so it is always app presentation. */
    if (browser == BROWSER_TABLESS)
        app->options.launcher.presentation = PRESENTATION_APP;
    if (app->options.launcher.presentation == PRESENTATION_APP &&
        browser == BROWSER_DEFAULT)
        return false;
    if (app->options.launcher.presentation == PRESENTATION_APP)
        arm_window_watch(app);
    return launch_browser_process(app, executable, url);
}

static bool build_launch_url(AppState *app, char *buffer, size_t capacity)
{
    char timeoutText[32];
    char argumentUtf8[MAX_LAUNCH_URL];
    const char *fragment = app->options.fsGateway ?
                           app->fsGateway.UrlFragment() : "";
    size_t used;
    size_t i;
    int timeoutLength = _snprintf(timeoutText, sizeof(timeoutText) - 1,
                                  "%lu", (unsigned long)app->options.idleSeconds);
    if (timeoutLength < 0)
        return false;
    timeoutText[sizeof(timeoutText) - 1] = 0;
    used = 0;
    if (used >= capacity ||
        !append_command_text(buffer, capacity, &used, app->server.Url(),
                             strlen(app->server.Url())))
        return false;
    if (fragment[0])
    {
        if (!append_command_text(buffer, capacity, &used, fragment,
                                 strlen(fragment)) ||
            !append_command_text(buffer, capacity, &used,
                                 "&zhapp_idle_timeout=",
                                 strlen("&zhapp_idle_timeout=")))
            return false;
    }
    else
    {
        if (!append_command_text(buffer, capacity, &used,
                                 "#zhapp_idle_timeout=",
                                 strlen("#zhapp_idle_timeout=")))
            return false;
    }
    if (!append_command_text(buffer, capacity, &used, timeoutText,
                             strlen(timeoutText)))
        return false;
    for (i = 0; i < app->options.applicationArguments.size(); ++i)
    {
        if (!wide_to_utf8_text(app->options.applicationArguments[i].c_str(),
                               argumentUtf8, sizeof(argumentUtf8)) ||
            !append_command_text(buffer, capacity, &used, "&zhapp_arg=",
                                 strlen("&zhapp_arg=")) ||
            !append_url_encoded(buffer, capacity, &used, argumentUtf8))
            return false;
    }
    return true;
}

static void show_tray_menu(AppState *app)
{
    HMENU menu = CreatePopupMenu();
    POINT point;
    if (!menu)
        return;
    AppendMenuW(menu, MF_STRING, ID_TRAY_OPEN, L"(re)Open app in browser");
    AppendMenuW(menu, MF_STRING, ID_TRAY_COPY, L"Copy URL");
    AppendMenuW(menu, MF_STRING, ID_TRAY_INFO, L"Show Info...");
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

static bool append_lifecycle_record(AppState *app, const char *event,
                                    int port, const char *token,
                                    const char *reason);

static void remove_tray_icon(AppState *app)
{
    BOOL removed = FALSE;
    DWORD error = ERROR_SUCCESS;
    char reason[192];

    if (!app)
        return;
    if (app->trayAdded)
    {
        SetLastError(ERROR_SUCCESS);
        removed = Shell_NotifyIconW(NIM_DELETE, &app->icon);
        error = GetLastError();
        _snprintf(reason, sizeof(reason) - 1,
                  "attempted=1,result=%u,error=%lu,hwnd=%p,uid=%u",
                  (unsigned int)(removed != FALSE), (unsigned long)error,
                  (void *)app->icon.hWnd, (unsigned int)app->icon.uID);
        reason[sizeof(reason) - 1] = 0;
        append_lifecycle_record(app, "TRAY_DELETE", app->server.Port(),
                                app->fsGateway.Token(), reason);
    }
    else
    {
        append_lifecycle_record(app, "TRAY_DELETE", app->server.Port(),
                                app->fsGateway.Token(),
                                "attempted=0,already-removed=1");
    }
    app->trayAdded = false;
    ZeroMemory(&app->icon, sizeof(app->icon));
}

static void format_tray_tip(AppState *app)
{
    const size_t cap = sizeof(app->icon.szTip) / sizeof(app->icon.szTip[0]);
    wchar_t probed[256];
    LPCWSTR file = file_name_only(app->server.ArchivePath());
    int port = app->server.Port();
    unsigned watching = (unsigned)app->watched.size();
    bool hasTitle = app->server.SniffTitle(probed,
                                           sizeof(probed) / sizeof(probed[0])) &&
                    probed[0] != 0;
    if (!hasTitle)
    {
        if (watching)
            _snwprintf(app->icon.szTip, cap - 1, L"%s:%d [watching %u]",
                       file, port, watching);
        else
            _snwprintf(app->icon.szTip, cap - 1, L"%s:%d", file, port);
        app->icon.szTip[cap - 1] = 0;
        return;
    }
    /* Build the suffix first so overflow truncates the title, never the
       file:port part. */
    {
        wchar_t suffix[128];
        wchar_t watchPart[32];
        size_t suffixLen;
        size_t maxTitle;
        _snwprintf(suffix, sizeof(suffix) / sizeof(suffix[0]) - 1,
                   L" (%s:%d)", file, port);
        suffix[sizeof(suffix) / sizeof(suffix[0]) - 1] = 0;
        if (watching)
        {
            _snwprintf(watchPart,
                       sizeof(watchPart) / sizeof(watchPart[0]) - 1,
                       L" [watching %u]", watching);
            watchPart[sizeof(watchPart) / sizeof(watchPart[0]) - 1] = 0;
            if (wcslen(suffix) + 1 < sizeof(suffix) / sizeof(suffix[0]))
                wcsncat(suffix, watchPart,
                        sizeof(suffix) / sizeof(suffix[0]) -
                        wcslen(suffix) - 1);
        }
        suffixLen = wcslen(suffix);
        maxTitle = suffixLen + 1 >= cap ? 0 : cap - 1 - suffixLen;
        if (wcslen(probed) > maxTitle)
            probed[maxTitle] = 0;
        _snwprintf(app->icon.szTip, cap - 1, L"%s%s", probed, suffix);
        app->icon.szTip[cap - 1] = 0;
    }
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
    format_tray_tip(app);
    if (Shell_NotifyIconW(NIM_ADD, &app->icon) == FALSE)
    {
        ZeroMemory(&app->icon, sizeof(app->icon));
        return false;
    }
    app->trayAdded = true;
    return true;
}

/* Refresh the hover tip after the watched set changes. UI thread only. */
static void update_tray_tip(AppState *app)
{
    if (!app || !app->trayAdded)
        return;
    format_tray_tip(app);
    Shell_NotifyIconW(NIM_MODIFY, &app->icon);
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
    case SHUTDOWN_REASON_WINDOW_GONE: return "window-gone";
    case SHUTDOWN_REASON_API_SHUTDOWN: return "api-shutdown";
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

static bool build_adjacent_stem_path(LPCWSTR executablePath,
                                     LPCWSTR extension, wchar_t *buffer,
                                     size_t capacity)
{
    const wchar_t *slash;
    const wchar_t *otherSlash;
    const wchar_t *dot;
    size_t stemLength;
    size_t extensionLength;

    if (!executablePath || !executablePath[0] || !extension || !extension[0] ||
        !buffer || capacity < 2)
        return false;
    slash = wcsrchr(executablePath, L'\\');
    otherSlash = wcsrchr(executablePath, L'/');
    if (otherSlash && (!slash || otherSlash > slash))
        slash = otherSlash;
    dot = wcsrchr(executablePath, L'.');
    if (!dot || (slash && dot <= slash))
        return false;
    stemLength = (size_t)(dot - executablePath);
    extensionLength = wcslen(extension);
    if (stemLength + extensionLength + 1 > capacity)
        return false;
    CopyMemory(buffer, executablePath, stemLength * sizeof(wchar_t));
    CopyMemory(buffer + stemLength, extension,
               (extensionLength + 1) * sizeof(wchar_t));
    return true;
}

static bool find_adjacent_content(wchar_t *result, size_t capacity)
{
    wchar_t executable[MAX_PATH * 4];
    wchar_t candidate[MAX_PATH * 4];
    const wchar_t *extensions[] = { L".zhapp", L".happ" };
    DWORD executableLength;
    DWORD attributes;
    size_t i;

    if (!result || capacity < 2)
        return false;
    executableLength = GetModuleFileNameW(0, executable,
                                          sizeof(executable) /
                                          sizeof(executable[0]));
    if (!executableLength || executableLength >= sizeof(executable) /
                             sizeof(executable[0]))
        return false;
    for (i = 0; i < sizeof(extensions) / sizeof(extensions[0]); ++i)
    {
        if (!build_adjacent_stem_path(executable, extensions[i], candidate,
                                      sizeof(candidate) / sizeof(candidate[0])))
            return false;
        attributes = GetFileAttributesW(candidate);
        if (attributes != INVALID_FILE_ATTRIBUTES &&
            !(attributes & FILE_ATTRIBUTE_DIRECTORY))
            return copy_wide(result, capacity, candidate);
    }
    return false;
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
    /* Remove the notification icon before any potentially slow server or
       gateway shutdown work.  A forced process termination cannot clean up
       afterward, so the visible shell state must be fixed first. */
    remove_tray_icon(app);
    append_lifecycle_record(app, "SHUTDOWN", port, token,
                            shutdown_reason_name(reason));
    if (app->window)
        KillTimer(app->window, ID_TIMER_IDLE);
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

/* Best-effort recognition of the --app browser window.  The index title is
   used only to find the window once; afterwards only its handle matters.
   If nothing is recognized, nothing changes and the idle timeout applies. */
static const ULONGLONG WINDOW_WATCH_SCAN_MILLISECONDS = 30000;
static const size_t MAX_WATCHED_WINDOWS = 16;

struct WindowScan
{
    const std::wstring *title;
    std::vector<HWND> *found;
};

static BOOL CALLBACK collect_title_windows(HWND window, LPARAM parameter)
{
    WindowScan *scan = (WindowScan *)parameter;
    wchar_t windowClass[32];
    wchar_t text[512];
    if (GetClassNameW(window, windowClass,
                      sizeof(windowClass) / sizeof(windowClass[0])) &&
        (wcscmp(windowClass, L"Chrome_WidgetWin_1") == 0 ||
         wcscmp(windowClass, L"TablessMain") == 0) &&
        GetWindowTextW(window, text, sizeof(text) / sizeof(text[0])) > 0 &&
        wcsstr(text, scan->title->c_str()))
        scan->found->push_back(window);
    return TRUE;
}

static void collect_title_matches(const std::wstring &title,
                                  std::vector<HWND> *found)
{
    WindowScan scan;
    scan.title = &title;
    scan.found = found;
    EnumWindows(collect_title_windows, (LPARAM)&scan);
}

static bool window_listed(const std::vector<HWND> &list, HWND window)
{
    size_t i;
    for (i = 0; i < list.size(); ++i)
        if (list[i] == window)
            return true;
    return false;
}

static void arm_window_watch(AppState *app)
{
    wchar_t title[256];
    if (!app)
        return;
    /* The armed flag also gates exact (marker) identification, which needs
       no title; set it whenever the watch is armed, even when sniffing
       below finds nothing for the sniffer to scan for. */
    InterlockedExchange(&app->watchArmed, 1);
    if (app->watchTitle.empty())
    {
        if (!app->server.SniffTitle(title, sizeof(title) / sizeof(title[0])))
            return;
        app->watchTitle = title;
    }
    /* Windows that already match belong to something else (for example
       another instance of the same app) and must never be adopted. */
    app->watchIgnored.clear();
    collect_title_matches(app->watchTitle, &app->watchIgnored);
    app->watchScanUntil = active_time_milliseconds() +
                          WINDOW_WATCH_SCAN_MILLISECONDS;
}

/* Called from the 1-second tick.  Returns true if it posted a shutdown. */
static bool poll_window_watch(AppState *app)
{
    size_t i;
    bool lost = false;
    if (!app || app->shutdownStarted)
        return false;
    if (app->watchScanUntil)
    {
        std::vector<HWND> found;
        /* Forget ignored windows that have closed, so a recycled handle
           value is not mistaken for the old window. */
        for (i = 0; i < app->watchIgnored.size();)
        {
            if (IsWindow(app->watchIgnored[i]))
                ++i;
            else
            {
                app->watchIgnored[i] = app->watchIgnored.back();
                app->watchIgnored.pop_back();
            }
        }
        collect_title_matches(app->watchTitle, &found);
        for (i = 0; i < found.size(); ++i)
        {
            char adopted[64];
            if (window_listed(app->watchIgnored, found[i]) ||
                window_listed(app->watched, found[i]) ||
                app->watched.size() >= MAX_WATCHED_WINDOWS)
                continue;
            app->watched.push_back(found[i]);
            _snprintf(adopted, sizeof(adopted) - 1, "watched=%u",
                      (unsigned)app->watched.size());
            adopted[sizeof(adopted) - 1] = 0;
            append_lifecycle_record(app, "WINDOW_ADOPTED", app->server.Port(),
                                    app->fsGateway.Token(), adopted);
            update_tray_tip(app);
        }
        if (active_time_milliseconds() >= app->watchScanUntil)
            app->watchScanUntil = 0;
    }
    /* While kept alive, closed windows stay listed so that unpinning after
       the last window is gone lets the server go. */
    if (app->keepAlive || app->watched.empty())
        return false;
    for (i = 0; i < app->watched.size();)
    {
        if (IsWindow(app->watched[i]))
            ++i;
        else
        {
            /* The project's minimal vector has no erase(): swap-remove. */
            app->watched[i] = app->watched.back();
            app->watched.pop_back();
            lost = true;
        }
    }
    if (lost)
        update_tray_tip(app);
    if (lost && app->watched.empty())
    {
        post_shutdown(app, SHUTDOWN_REASON_WINDOW_GONE);
        return true;
    }
    return false;
}

/* Request-thread side of POST /__zhapp/shutdown. Only posts; the UI
   thread owns the teardown. Never touches UI-thread-owned state. */
static void request_shutdown_message(void *opaque)
{
    AppState *app = (AppState *)opaque;
    if (!app || !app->window)
        return;
    PostMessageW(app->window, WM_ZHAPP_SHUTDOWN,
                 (WPARAM)SHUTDOWN_REASON_API_SHUTDOWN, 0);
}

/* Request-thread side of GET /__zhapp/window?id=. Returns 1 when at least
 * one window matched (each match is posted to the UI thread for adoption),
 * 0 when none matched yet, and -1 when window watching is not active for
 * this session. Never touches UI-thread-owned state; EnumWindows and
 * PostMessageW are safe off the UI thread. */
static int try_register_window_marker(void *opaque, const char *marker)
{
    AppState *app = (AppState *)opaque;
    std::wstring wide;
    std::vector<HWND> found;
    const char *cursor;
    size_t i;
    if (!app || !marker ||
        InterlockedCompareExchange(&app->watchArmed, 0, 0) == 0)
        return -1;
    for (cursor = marker; *cursor; ++cursor)
        wide.push_back((wchar_t)(unsigned char)*cursor);
    collect_title_matches(wide, &found);
    for (i = 0; i < found.size(); ++i)
        PostMessageW(app->window, WM_ZHAPP_WINDOW, 0, (LPARAM)found[i]);
    return found.empty() ? 0 : 1;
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
        if (app && wParam == ID_TIMER_IDLE && !poll_window_watch(app) &&
            !app->keepAlive &&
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
    case WM_ZHAPP_NATIVE_DIALOG:
        TRACE_EVENT("WM_ZHAPP_NATIVE_DIALOG:ui-received");
        if (app && lParam)
            run_native_dialog((NativeDialogPrompt *)lParam);
        return 0;
    case WM_ZHAPP_WINDOW:
        if (app && lParam)
        {
            HWND adopted = (HWND)lParam;
            /* Marker-matched windows skip watchIgnored: the unique marker
               already proves they are ours. Otherwise the same adoption
               rules as the title scan. */
            if (IsWindow(adopted) &&
                !window_listed(app->watched, adopted) &&
                app->watched.size() < MAX_WATCHED_WINDOWS)
            {
                char adoptedDetail[64];
                app->watched.push_back(adopted);
                _snprintf(adoptedDetail, sizeof(adoptedDetail) - 1,
                          "watched=%u", (unsigned)app->watched.size());
                adoptedDetail[sizeof(adoptedDetail) - 1] = 0;
                append_lifecycle_record(app, "WINDOW_ADOPTED",
                                        app->server.Port(),
                                        app->fsGateway.Token(), adoptedDetail);
                update_tray_tip(app);
            }
        }
        return 0;
    case WM_ZHAPP_SHUTDOWN:
        if (app)
            post_shutdown(app, (ShutdownReason)wParam);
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
                char url[MAX_LAUNCH_URL];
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
            /* WM_CLOSE is the last guaranteed opportunity before an external
               test timeout or forced termination. Remove the shell entry
               before even the diagnostic file write below. */
            remove_tray_icon(app);
            append_lifecycle_record(app, "WM_CLOSE", app->server.Port(),
                                    app->fsGateway.Token(),
                                    shutdown_reason_name(reason));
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

#ifdef ZHAPP_FILE_MANAGER
/*
 * Test-only process stub: --test-stub marker [exitcode] writes a marker
 * file and exits, so the exec routes can be tested without launching any
 * real program.  The marker content is $ZHAPP_STUB_VALUE when set, else
 * "ok".  Not part of the product surface: hidden from usage text, and
 * arguments after -- never trigger it.
 */
static int run_test_stub(LPWSTR *arguments, int count, int first)
{
    wchar_t marker[MAX_PATH * 4];
    wchar_t value[32768];
    DWORD valueLength;
    char *narrow;
    int narrowLength;
    DWORD exitCode = 0;
    HANDLE file;
    DWORD written = 0;
    if (first >= count ||
        wcslen(arguments[first]) >= sizeof(marker) / sizeof(marker[0]))
        return 2;
    wcscpy(marker, arguments[first]);
    if (first + 1 < count && !parse_unsigned(arguments[first + 1], &exitCode))
        return 2;
    valueLength = GetEnvironmentVariableW(L"ZHAPP_STUB_VALUE", value,
                                          sizeof(value) / sizeof(value[0]));
    if (!valueLength || valueLength >= sizeof(value) / sizeof(value[0]))
    {
        value[0] = L'o'; value[1] = L'k'; value[2] = 0;
        valueLength = 2;
    }
    narrowLength = WideCharToMultiByte(CP_UTF8, 0, value, valueLength,
                                       0, 0, 0, 0);
    if (narrowLength <= 0) return 1;
    narrow = (char *)HeapAlloc(GetProcessHeap(), 0, (size_t)narrowLength);
    if (!narrow) return 1;
    if (WideCharToMultiByte(CP_UTF8, 0, value, valueLength, narrow,
                            narrowLength, 0, 0) != narrowLength)
    {
        HeapFree(GetProcessHeap(), 0, narrow);
        return 1;
    }
    file = CreateFileW(marker, GENERIC_WRITE, 0, 0, CREATE_ALWAYS,
                       FILE_ATTRIBUTE_NORMAL, 0);
    if (file == INVALID_HANDLE_VALUE)
    {
        HeapFree(GetProcessHeap(), 0, narrow);
        return 1;
    }
    if (!WriteFile(file, narrow, (DWORD)narrowLength, &written, 0) ||
        written != (DWORD)narrowLength)
    {
        CloseHandle(file);
        HeapFree(GetProcessHeap(), 0, narrow);
        return 1;
    }
    CloseHandle(file);
    HeapFree(GetProcessHeap(), 0, narrow);
    return (int)exitCode;
}
#endif

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous,
                   LPSTR commandLine, int showCommand)
{
    MSG message;
    AppState app;
    previous = previous;
    commandLine = commandLine;
    showCommand = showCommand;
#ifdef ZHAPP_FILE_MANAGER
    {
        int stubCount = 0;
        LPWSTR *stubArgs = CommandLineToArgvW(GetCommandLineW(), &stubCount);
        int stubIndex;
        if (stubArgs)
        {
            for (stubIndex = 1; stubIndex < stubCount; ++stubIndex)
            {
                if (!wcscmp(stubArgs[stubIndex], L"--"))
                    break;
                if (!wcscmp(stubArgs[stubIndex], L"--test-stub"))
                {
                    int stubCode = run_test_stub(stubArgs, stubCount,
                                                 stubIndex + 1);
                    LocalFree(stubArgs);
                    return stubCode;
                }
            }
            LocalFree(stubArgs);
        }
    }
#endif
    app.instance = instance;
    g_app = &app;
    ZhappTraceInstall();
    TRACE_EVENT("winmain-enter");
    trace_stack("calibration-before");
    trace_stack_callee();
    trace_stack("calibration-after");

    if (!parse_options(&app.options))
    {
        show_usage();
        return 2;
    }
    if (app.options.showHelp)
    {
        show_usage();
        return 0;
    }
    if (app.options.showVersion)
    {
        show_version();
        return 0;
    }
    if (!app.options.hasContent &&
        find_adjacent_content(app.options.contentPath,
                              sizeof(app.options.contentPath) /
                              sizeof(app.options.contentPath[0])))
        app.options.hasContent = true;
    if (!app.options.hasContent)
    {
        if (!show_launcher_config(&app.options, instance))
            return 0;
    }
    app.options.hasContent = true;
    app.server.SetApplicationArguments(app.options.applicationArguments);
    app.server.SetWindowMarkerHandler(try_register_window_marker, &app);
    app.server.SetShutdownHandler(request_shutdown_message, &app);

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
        app.fsGateway.SetNativeDialogCallback(show_native_dialog, &app);
        if (app.options.hasAllowSpec)
            app.fsGateway.SetAllowedAccess(app.options.allowAccess);
        if (!app.server.ReadEntrypointPermissionManifest(&permissionManifest,
                                                          &permissionManifestPresent) ||
            (permissionManifestPresent &&
             !parse_permission_manifest(permissionManifest, &permissionPolicy)) ||
            !build_gateway_identity(&app.server, &identity, &identityStorage,
                                    &permissionManifest,
                                    permissionManifestPresent) ||
            !app.fsGateway.SetApplicationIdentity(&identity) ||
            !configure_gateway_storage(&app.server, &app.fsGateway) ||
            !app.fsGateway.Prepare(0, app.options.hasResumeToken ?
                                    app.options.resumeToken : 0))
        {
            shutdown_app(&app, SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE);
            MessageBoxW(0, L"The filesystem gateway could not be prepared.",
                        L"zhapp", MB_OK | MB_ICONERROR);
            return 1;
        }
        apply_manifest_window(&app.options, &permissionPolicy);
        app.hasStartupPermissionManifest = permissionManifestPresent;
        app.startupPermissionAccess = permissionPolicy.access;
        app.startupPermissionScope = permissionPolicy.scope;
        TRACE_EVENT("gateway-prepared");
    }
    else
    {
        ByteBuffer permissionManifest;
        PermissionManifest permissionPolicy;
        bool permissionManifestPresent = false;
        if (!app.server.ReadEntrypointPermissionManifest(&permissionManifest,
                                                          &permissionManifestPresent) ||
            (permissionManifestPresent &&
             !parse_permission_manifest(permissionManifest, &permissionPolicy)))
        {
            shutdown_app(&app, SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE);
            MessageBoxW(0, L"The application manifest is invalid.", L"zhapp",
                        MB_OK | MB_ICONERROR);
            return 1;
        }
        apply_manifest_window(&app.options, &permissionPolicy);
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
    /* An explicit --allow spec is the complete policy: the manifest's
       access bits are not consulted and nothing prompts. Its window
       value was already applied above. */
    if (!app.options.hasAllowSpec && app.hasStartupPermissionManifest &&
        app.startupPermissionAccess)
    {
        std::wstring folder;
        char folderUtf8[MAX_PATH * 8];
        if (!permission_default_folder(app.server.ArchivePath(),
                                       &folder) ||
            !wide_to_utf8_text(folder.c_str(), folderUtf8, sizeof(folderUtf8)))
        {
            shutdown_app(&app, SHUTDOWN_REASON_STARTUP_GATEWAY_FAILURE);
            if (app.window)
                DestroyWindow(app.window);
            MessageBoxW(0, L"The application's declared filesystem permissions "
                           L"could not be prepared.", L"zhapp",
                        MB_OK | MB_ICONWARNING);
            return 1;
        }
        /* Denying startup consent must not prevent the HTML application from
           loading.  The gateway remains fail-closed and later filesystem
           requests use the normal permission-required path. */
        app.fsGateway.RequestPermission(folderUtf8,
                                        app.startupPermissionAccess,
                                        app.startupPermissionScope);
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
        char launchUrl[MAX_LAUNCH_URL];
        if (app.options.hasReadyFile &&
            (!build_launch_url(&app, launchUrl, sizeof(launchUrl)) ||
             !write_ready_file(app.options.readyFile, launchUrl)))
        {
            MessageBoxW(app.window, L"Could not write the ready file.", L"zhapp",
                        MB_OK | MB_ICONWARNING);
        }
    }
    if (getenv("ZHAPP_TEST_WATCH_WINDOW") &&
        strcmp(getenv("ZHAPP_TEST_WATCH_WINDOW"), "1") == 0)
        arm_window_watch(&app);
    if (!app.options.noBrowser && !open_browser(&app))
        MessageBoxW(app.window, L"The selected browser could not be launched.",
                    L"zhapp", MB_OK | MB_ICONERROR);

    {
        int messageResult = GetMessageW(&message, 0, 0, 0);
        int exitPort = app.server.Port();
        char exitToken[64];
        const char *activeToken = app.fsGateway.Token();
        strncpy(exitToken, activeToken ? activeToken : "-",
                sizeof(exitToken) - 1);
        exitToken[sizeof(exitToken) - 1] = 0;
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
        if (messageResult >= 0)
            append_lifecycle_record(&app, "CLEAN_EXIT", exitPort, exitToken,
                                    "message-loop-return");
        g_app = 0;
        return messageResult < 0 ? 1 : (int)message.wParam;
    }
}
