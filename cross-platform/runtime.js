(function (global) {
  'use strict';

  var DEFAULT_IDLE = 60 * 60;
  var DEFAULT_TIMEOUT = 10;
  var hash = (global.location && global.location.hash) || '';
  var metadata = {};
  var callbacks = {};
  var token = '';
  var idleTimeoutSeconds;
  var pingIntervalSeconds;
  var requestTimeoutSeconds;
  var timer = null;
  var request = null;
  var running = false;
  var restartRequest = null;
  var restartCommand = null;
  var state = { attempts: 0, successes: 0, failures: 0,
    inFlight: false, lastAttemptAt: null, lastSuccessAt: null,
    lastFailureAt: null, disconnected: false };

  function number(value, fallback) {
    value = Number(value);
    return isFinite(value) && value > 0 ? value : fallback;
  }

  function decode(value) {
    try { return decodeURIComponent(value.replace(/\+/g, ' ')); }
    catch (unused) { return value; }
  }

  function readHash() {
    var text = hash.charAt(0) === '#' ? hash.slice(1) : hash;
    var parts = text ? text.split('&') : [];
    var i, equals, name;
    for (i = 0; i < parts.length; ++i) {
      equals = parts[i].indexOf('=');
      name = equals < 0 ? parts[i] : parts[i].slice(0, equals);
      if (name) metadata[decode(name)] = decode(equals < 0 ? '' : parts[i].slice(equals + 1));
    }
    token = metadata.zhapp_token || '';
    idleTimeoutSeconds = number(metadata.zhapp_idle_timeout || metadata.zhapp_idle_seconds, DEFAULT_IDLE);
    pingIntervalSeconds = number(metadata.zhapp_ping_interval, idleTimeoutSeconds / 2);
    requestTimeoutSeconds = number(metadata.zhapp_ping_timeout, DEFAULT_TIMEOUT);
  }

  function snapshot() {
    return { running: running, inFlight: state.inFlight,
      attempts: state.attempts, successes: state.successes, failures: state.failures,
      idleTimeoutSeconds: idleTimeoutSeconds, pingIntervalSeconds: pingIntervalSeconds,
      requestTimeoutSeconds: requestTimeoutSeconds,
      restartCommandCached: restartCommand !== null,
      lastAttemptAt: state.lastAttemptAt, lastSuccessAt: state.lastSuccessAt,
      lastFailureAt: state.lastFailureAt, disconnected: state.disconnected };
  }

  function emit(name, detail) {
    var list = callbacks[name] || [], i, event;
    if (global.dispatchEvent && global.CustomEvent) {
      event = new global.CustomEvent(name, { detail: detail });
      global.dispatchEvent(event);
    }
    for (i = 0; i < list.length; ++i) list[i](detail);
  }

  function on(name, callback) {
    if (typeof callback !== 'function') return function () {};
    if (!callbacks[name]) callbacks[name] = [];
    callbacks[name].push(callback);
    return function () { off(name, callback); };
  }

  function off(name, callback) {
    var list = callbacks[name] || [], index = list.indexOf(callback);
    if (index >= 0) list.splice(index, 1);
  }

  function schedule() {
    if (timer !== null) global.clearTimeout(timer);
    timer = running ? global.setTimeout(function () { timer = null; ping('timer'); },
                                        pingIntervalSeconds * 1000) : null;
  }

  function ping(source) {
    var controller = typeof global.AbortController === 'function' ? new global.AbortController() : null;
    var timeout = null;
    if (request) return request;
    state.attempts += 1;
    state.lastAttemptAt = new Date().toISOString();
    state.inFlight = true;
    emit('zhapp:ping-start', { source: source, state: snapshot() });
    if (controller) timeout = global.setTimeout(function () { controller.abort(); }, requestTimeoutSeconds * 1000);
    try {
      request = global.fetch('/__zhapp/ping', { method: 'GET', mode: 'same-origin',
        credentials: 'omit', cache: 'no-store', redirect: 'error',
        signal: controller ? controller.signal : undefined });
    } catch (error) { request = Promise.reject(error); }
    return Promise.resolve(request).then(function (response) {
      if (!response || !response.ok) throw new Error('HTTP ' + (response ? response.status : 0));
      state.successes += 1; state.lastSuccessAt = new Date().toISOString();
      state.disconnected = false; emit('zhapp:ping-success', snapshot());
      return response;
    }, function (error) {
      state.failures += 1; state.lastFailureAt = new Date().toISOString();
      state.disconnected = true; emit('zhapp:ping-failure', { error: error, state: snapshot() });
      throw error;
    }).then(function (value) {
      if (timeout !== null) global.clearTimeout(timeout);
      request = null; state.inFlight = false; schedule(); return value;
    }, function (error) {
      if (timeout !== null) global.clearTimeout(timeout);
      request = null; state.inFlight = false; schedule(); throw error;
    });
  }

  function getRestartCommand() {
    if (restartCommand !== null) return Promise.resolve(restartCommand);
    if (restartRequest !== null) return restartRequest;
    if (!token) return Promise.reject(new Error('No launch token'));
    restartRequest = fetch('/__zhapp/restart-command', { method: 'GET', mode: 'same-origin',
      credentials: 'omit', cache: 'no-store', redirect: 'error',
      headers: { Authorization: 'Bearer ' + token } }).then(function (response) {
        if (!response.ok) throw new Error('HTTP ' + response.status);
        return response.text();
      }).then(function (value) {
        restartCommand = value; restartRequest = null;
        emit('zhapp:restart-command', { command: value }); return value;
      }, function (error) {
        restartRequest = null; emit('zhapp:restart-command-failure', { error: error }); throw error;
      });
    return restartRequest;
  }

  function start() {
    if (running) return request || Promise.resolve({ alreadyRunning: true });
    running = true; emit('zhapp:runtime-start', snapshot());
    return ping('startup');
  }

  function stop() {
    running = false; if (timer !== null) global.clearTimeout(timer); timer = null;
    if (request && request.abort) request.abort();
    emit('zhapp:runtime-stop', snapshot());
  }

  readHash();
  if (global.document && global.document.addEventListener) {
    global.document.addEventListener('visibilitychange', function () {
      if (global.document.visibilityState === 'visible') ping('visible').catch(function () {});
      emit('zhapp:visibility', { state: global.document.visibilityState });
    });
  }
  global.zhappRuntime = { version: 1, metadata: { idleTimeoutSeconds: idleTimeoutSeconds,
    pingIntervalSeconds: pingIntervalSeconds, requestTimeoutSeconds: requestTimeoutSeconds,
    hasToken: !!token }, start: start, stop: stop,
    ping: function () { return ping('manual'); }, getRestartCommand: getRestartCommand,
    getState: snapshot, on: on, off: off };
  start().catch(function () {});
  if (token) getRestartCommand().catch(function () {});
}(window));
