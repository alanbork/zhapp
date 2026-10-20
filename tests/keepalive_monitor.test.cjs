'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

const source = fs.readFileSync(`${__dirname}/keepalive-monitor.html`, 'utf8')
  .match(/<script\b[^>]*>([\s\S]*?)<\/script\s*>/i)[1];

function runMonitor(fetchImpl, hash = '#zhapp_idle_timeout=300') {
  const elements = new Map();
  const eventItems = [];
  const ids = [
    'status', 'idle-timeout', 'cadence', 'request-timeout', 'counts',
    'last-attempt', 'last-success', 'first-failure', 'next-attempt', 'visibility', 'events'
  ];
  for (const id of ids) {
    elements.set(id, { textContent: '', className: '', children: [], scrollTop: 0 });
  }
  elements.get('first-failure').textContent = '—';
  const events = elements.get('events');
  events.appendChild = item => {
    eventItems.push(item);
    events.children = eventItems;
  };
  events.removeChild = item => {
    const index = eventItems.indexOf(item);
    if (index >= 0) eventItems.splice(index, 1);
  };

  const timers = [];
  const context = vm.createContext({
    AbortController,
    Date,
    URLSearchParams,
    console,
    location: { hash },
    document: {
      visibilityState: 'visible',
      getElementById: id => elements.get(id),
      addEventListener: () => {},
      createElement: () => ({ textContent: '', className: '' }),
    },
    fetch: fetchImpl,
    setTimeout: (callback, delay) => {
      const timer = { callback, delay, active: true };
      timers.push(timer);
      return timer;
    },
    clearTimeout: timer => { if (timer) timer.active = false; },
  });
  vm.runInContext(source, context, { filename: 'keepalive-monitor.html' });
  return {
    status: elements.get('status'),
    cadence: elements.get('cadence'),
    counts: elements.get('counts'),
    firstFailure: elements.get('first-failure'),
    nextAttempt: elements.get('next-attempt'),
    events: eventItems,
    timers,
    activeTimerDelays: () => timers.filter(timer => timer.active).map(timer => timer.delay),
    fireNextTimer: () => {
      const timer = timers.find(candidate => candidate.active && candidate.delay >= 1000);
      assert.ok(timer, 'expected an active cadence timer');
      timer.active = false;
      timer.callback();
    },
  };
}

function flush() {
  return new Promise(resolve => setImmediate(resolve));
}

function assertTimerNear(actual, expected) {
  assert.equal(actual.length, 1);
  assert.ok(actual[0] <= expected && actual[0] >= expected - 100,
    `expected timer near ${expected}ms, got ${actual[0]}ms`);
}

test('keep-alive monitor uses a conservative visible cadence and records each ping', async () => {
  const monitor = runMonitor(async () => ({ ok: true, status: 200 }));
  await flush();
  assert.equal(monitor.cadence.textContent, '30s (target)');
  assertTimerNear(monitor.activeTimerDelays(), 30000);
  assert.equal(monitor.counts.textContent, '1 total / 1 successes / 0 failures');
  assert.equal(monitor.firstFailure.textContent, '—');
  assert.match(monitor.status.textContent, /Ping #1 OK/);
  assert.equal(monitor.events.length, 2);
  assert.match(monitor.events[0].textContent, /ARMED/);
  assert.match(monitor.events[1].textContent, /#1 OK.*started.*finished.*scheduled.*HTTP 200.*response time/);
  assert.doesNotMatch(monitor.events[1].textContent, /PENDING/);
});

test('keep-alive monitor records an endpoint failure without hiding it in an alert', async () => {
  const monitor = runMonitor(async () => { throw new Error('connection refused'); });
  await flush();
  assert.equal(monitor.counts.textContent, '1 total / 0 successes / 1 failures');
  assert.match(monitor.firstFailure.textContent,
    /^#1 — started .*browser late by .*; response time .*; connection refused$/);
  assert.match(monitor.status.textContent, /PING DOWN.*connection refused/);
  assert.match(monitor.events[1].textContent, /#1 FAIL.*started.*finished.*response time.*connection refused/);
  assertTimerNear(monitor.activeTimerDelays(), 30000);
});

test('keep-alive monitor honors a shorter diagnostic cadence from the URL hash', async () => {
  const monitor = runMonitor(async () => ({ ok: true, status: 204 }),
    '#zhapp_idle_timeout=60&zhapp_ping_interval=7');
  await flush();
  assert.equal(monitor.cadence.textContent, '7s (target)');
  assertTimerNear(monitor.activeTimerDelays(), 7000);
});

test('keep-alive monitor retains the complete history instead of dropping older rows', async () => {
  const monitor = runMonitor(async () => ({ ok: true, status: 204 }));
  await flush();
  for (let index = 0; index < 105; index++) {
    monitor.fireNextTimer();
    await flush();
  }

  assert.equal(monitor.counts.textContent, '106 total / 106 successes / 0 failures');
  assert.equal(monitor.events.length, 107); // ARMED plus one row for each attempt.
  assert.match(monitor.events[1].textContent, /^#1 OK/);
  assert.match(monitor.events[monitor.events.length - 1].textContent, /^#106 OK/);
});

test('keep-alive monitor stops after ten consecutive failures', async () => {
  const monitor = runMonitor(async () => { throw new Error('connection refused'); });
  await flush();
  for (let index = 0; index < 8; index++) {
    monitor.fireNextTimer();
    await flush();
  }
  assert.equal(monitor.activeTimerDelays().length, 1);

  monitor.fireNextTimer();
  await flush();

  assert.equal(monitor.counts.textContent, '10 total / 0 successes / 10 failures');
  assert.match(monitor.status.textContent, /Stopped after 10 consecutive failures/);
  assert.equal(monitor.nextAttempt.textContent, '—');
  assert.deepEqual(monitor.activeTimerDelays(), []);
  assert.match(monitor.events[monitor.events.length - 1].textContent,
    /STOPPED.*10 consecutive failures.*no further attempts scheduled/);
});

test('a success resets the consecutive-failure stop counter', async () => {
  let calls = 0;
  const monitor = runMonitor(async () => {
    calls++;
    if (calls === 10) return { ok: true, status: 204 };
    throw new Error('connection refused');
  });
  await flush();
  for (let index = 0; index < 9; index++) {
    monitor.fireNextTimer();
    await flush();
  }
  assert.equal(monitor.counts.textContent, '10 total / 1 successes / 9 failures');
  assert.equal(monitor.activeTimerDelays().length, 1);

  for (let index = 0; index < 9; index++) {
    monitor.fireNextTimer();
    await flush();
  }
  assert.equal(monitor.counts.textContent, '19 total / 1 successes / 18 failures');
  assert.equal(monitor.activeTimerDelays().length, 1);
  assert.match(monitor.firstFailure.textContent, /^#1 — started .*browser late by/);
});
