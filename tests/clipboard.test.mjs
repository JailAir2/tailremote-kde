import test from 'node:test';
import assert from 'node:assert/strict';
import { installTransfer } from '../web/transfer.js';

function deferred() {
  let resolve, reject;
  const promise = new Promise((res, rej) => {
    resolve = res;
    reject = rej;
  });
  return { promise, resolve, reject };
}

async function flushMicrotasks(turns = 8) {
  for (let i = 0; i < turns; i++) {
    await Promise.resolve();
  }
}

function makeClassList() {
  const set = new Set();
  return {
    add: (...cs) => cs.forEach((c) => set.add(c)),
    remove: (...cs) => cs.forEach((c) => set.delete(c)),
    contains: (c) => set.has(c),
    toggle(c, force) {
      if (force === undefined) {
        if (set.has(c)) { set.delete(c); return false; }
        set.add(c);
        return true;
      }
      if (force) set.add(c);
      else set.delete(c);
      return Boolean(force);
    },
  };
}

function makeElement(id = '') {
  return {
    id,
    hidden: true,
    textContent: '',
    onclick: null,
    offsetWidth: 0,
    offsetHeight: 0,
    style: {},
    dataset: {},
    classList: makeClassList(),
    setAttribute() {},
    querySelectorAll: () => [],
    closest: () => null,
    append() {},
    click() {},
    remove() {},
    replaceChildren() {},
    focus() {},
  };
}

function createFakeClock() {
  let now = 1000;
  let nextId = 1;
  const timers = new Map();
  const origSetTimeout = globalThis.setTimeout;
  const origClearTimeout = globalThis.clearTimeout;
  const origPerf = globalThis.performance;

  globalThis.performance = { now: () => now };
  globalThis.setTimeout = (fn, delay = 0) => {
    const id = nextId++;
    timers.set(id, { fn, runAt: now + Math.max(0, Number(delay) || 0) });
    return id;
  };
  globalThis.clearTimeout = (id) => {
    timers.delete(id);
  };

  async function advance(ms) {
    const target = now + ms;
    while (true) {
      let earliestId = null;
      let earliestAt = Infinity;
      for (const [id, entry] of timers.entries()) {
        if (entry.runAt <= target && entry.runAt < earliestAt) {
          earliestAt = entry.runAt;
          earliestId = id;
        }
      }
      if (earliestId === null) break;
      const entry = timers.get(earliestId);
      timers.delete(earliestId);
      now = entry.runAt;
      entry.fn();
      await flushMicrotasks();
    }
    now = target;
    await flushMicrotasks();
  }

  function restore() {
    timers.clear();
    globalThis.setTimeout = origSetTimeout;
    globalThis.clearTimeout = origClearTimeout;
    globalThis.performance = origPerf;
  }

  return { advance, restore };
}

function createClipboardHarness({ session = { id: 'sess-A' } } = {}) {
  const windowListeners = new Map();
  const docListeners = new Map();
  const stageListeners = new Map();
  const add = (map, type, fn) => {
    if (!map.has(type)) map.set(type, new Set());
    map.get(type).add(fn);
  };
  const emit = (map, type, ev = {}) => {
    for (const fn of map.get(type) ?? []) fn(ev);
  };

  const els = new Map([
    ['transferToast', makeElement('transferToast')],
    ['transferToastText', makeElement('transferToastText')],
    ['transferToastAction', makeElement('transferToastAction')],
    ['transferToastDismiss', makeElement('transferToastDismiss')],
    ['transferQueue', makeElement('transferQueue')],
    ['transferQueueTitle', makeElement('transferQueueTitle')],
    ['transferQueueList', makeElement('transferQueueList')],
    ['transferQueueToggle', makeElement('transferQueueToggle')],
    ['dropDock', makeElement('dropDock')],
    ['dropCursorBadge', makeElement('dropCursorBadge')],
    ['dropCursorLabel', makeElement('dropCursorLabel')],
  ]);

  let focused = true;
  let docHidden = false;
  let currentSession = session;

  globalThis.window = {
    innerWidth: 1280,
    innerHeight: 720,
    addEventListener: (type, fn) => add(windowListeners, type, fn),
    removeEventListener() {},
  };
  globalThis.document = {
    get hidden() { return docHidden; },
    hasFocus: () => focused,
    getElementById: (id) => els.get(id) || null,
    addEventListener: (type, fn) => add(docListeners, type, fn),
    removeEventListener() {},
    createElement: (tag) => makeElement(tag),
    createDocumentFragment: () => makeElement('frag'),
    body: { append() {} },
  };
  globalThis.requestAnimationFrame = (cb) => setTimeout(cb, 0);

  let localText = '';
  let localItems = null;
  const writeCalls = [];
  let writeHandler = async (text) => {
    localText = text;
  };

  Object.defineProperty(globalThis, 'navigator', {
    configurable: true,
    value: {
      clipboard: {
        async read() {
          if (localItems !== null) return localItems;
          return [];
        },
        async readText() {
          return localText;
        },
        async writeText(text) {
          writeCalls.push(text);
          return writeHandler(text);
        },
      },
    },
  });

  const fetchCalls = [];
  let fetchHandler = async (url, init) => {
    const body = init?.body ? JSON.parse(init.body) : undefined;
    return {
      ok: true,
      status: 200,
      async text() {
        return JSON.stringify(init?.method === 'GET' ? { text: '' } : {});
      },
      _parsed: body,
    };
  };

  globalThis.fetch = async (url, init = {}) => {
    const record = {
      url,
      method: init.method || 'GET',
      body: init.body ? JSON.parse(init.body) : undefined,
      signal: init.signal,
    };
    fetchCalls.push(record);
    return fetchHandler(url, init, record);
  };

  const xhrCalls = [];
  let xhrHandler = null;
  globalThis.XMLHttpRequest = class MockXHR {
    constructor() {
      this.headers = {};
      this.upload = {};
      this.status = 200;
      this.responseText = '';
    }
    open(method, url) {
      this.method = method;
      this.url = url;
    }
    setRequestHeader(k, v) {
      this.headers[k] = v;
    }
    send(body) {
      const record = { method: this.method, url: this.url, headers: { ...this.headers }, body };
      xhrCalls.push(record);
      const name = decodeURIComponent(this.headers['X-Filename'] || 'file');
      const tid = this.headers['X-Transfer-Id'] || 'tr-mock';
      const complete = () => {
        this.status = 200;
        this.responseText = JSON.stringify({ name, path: `${tid}/${name}` });
        this.onload?.();
      };
      if (xhrHandler) {
        xhrHandler(record, complete, this);
      } else {
        queueMicrotask(complete);
      }
    }
    abort() {
      queueMicrotask(() => this.onabort?.());
    }
  };

  const stage = makeElement('stage');
  stage.addEventListener = (type, fn) => add(stageListeners, type, fn);
  stage.removeEventListener = () => {};
  const transfer = installTransfer({
    stage,
    zoom: { frame: { left: 0, top: 0, width: 1280, height: 720 } },
    getCurrent: () => currentSession,
    getDisplay: () => ({ id: 'display-1' }),
    getHostName: () => 'TestHost',
  });

  return {
    transfer,
    els,
    fetchCalls,
    xhrCalls,
    writeCalls,
    setLocalText(t) { localText = t; localItems = null; },
    setLocalItems(items) { localItems = items; },
    setWriteHandler(fn) { writeHandler = fn; },
    setFetchHandler(fn) { fetchHandler = fn; },
    setXhrHandler(fn) { xhrHandler = fn; },
    setSession(s) { currentSession = s; },
    setFocused(v) { focused = v; },
    emitWindow(type, ev = {}) { emit(windowListeners, type, ev); },
    emitStage(type, ev = {}) { emit(stageListeners, type, ev); },
    blur() {
      focused = false;
      emit(windowListeners, 'blur');
    },
    hide() {
      docHidden = true;
      emit(docListeners, 'visibilitychange');
    },
    show() {
      docHidden = false;
      focused = true;
      emit(docListeners, 'visibilitychange');
    },
  };
}

test('cross-device text, rich HTML, and image/file clipboard sync paths', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness();

    // Text sync
    h.setLocalText('hello remote');
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.fetchCalls.length, 1);
    assert.equal(h.fetchCalls[0].method, 'POST');
    assert.deepEqual(h.fetchCalls[0].body, { text: 'hello remote' });

    // Duplicate local text is deduplicated by lastLocalSig
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.fetchCalls.length, 1);

    // Rich HTML with media syncs html + text
    h.setLocalItems([
      {
        types: ['text/html', 'text/plain'],
        async getType(type) {
          if (type === 'text/html') return { text: async () => '<img src="data:image/png;base64,AA=="><b>Hi</b>' };
          return { text: async () => 'Hi' };
        },
      },
    ]);
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.fetchCalls.length, 2);
    assert.deepEqual(h.fetchCalls[1].body, {
      html: '<img src="data:image/png;base64,AA=="><b>Hi</b>',
      text: 'Hi',
    });

    // Image clipboard item uploads via XHR then commits files array to /api/clipboard
    const pngBlob = new Blob([new Uint8Array([0x89, 0x50, 0x4e, 0x47, 1, 2, 3, 4])], { type: 'image/png' });
    h.setLocalItems([
      {
        types: ['image/png'],
        async getType() { return pngBlob; },
      },
    ]);
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.xhrCalls.length, 1);
    assert.equal(h.xhrCalls[0].url, '/api/files/upload');
    assert.equal(h.xhrCalls[0].headers['X-Destination'], 'clipboard');
    assert.equal(h.fetchCalls.length, 3);
    assert.equal(h.fetchCalls[2].method, 'POST');
    assert.equal(Array.isArray(h.fetchCalls[2].body.files), true);
    assert.equal(h.fetchCalls[2].body.files.length, 1);

    // Remote-to-local file notification shows download toast
    await h.transfer.handleRemoteMessage({
      type: 'clipboard-file',
      token: 'tok-123',
      name: 'report.pdf',
      size: 2048,
    });
    assert.equal(h.els.get('transferToast').hidden, false);
    assert.equal(h.els.get('transferToastAction').hidden, false);
  } finally {
    clock.restore();
  }
});

test('remote-internal preservation prevents stale local overwrite within 25ms and after blur', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness();
    h.setLocalText('stale local');

    // Remote sends text -> within 25ms window, paste flushes pending write instead of POSTing stale local
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'fresh remote' });
    assert.equal(h.writeCalls.length, 0);
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.deepEqual(h.writeCalls, ['fresh remote']);
    assert.equal(h.fetchCalls.length, 0);

    // Remote rich copy snapshots local clipboard; blur + visibilitychange without local change must NOT overwrite remote
    h.setLocalText('stale local');
    await h.transfer.handleRemoteMessage({ type: 'clipboard-rich' });
    await flushMicrotasks();
    h.blur();
    h.hide();
    h.show();
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.fetchCalls.length, 0);

    // Copying brand-new local text while blurred DOES sync to remote on paste
    h.blur();
    h.setLocalText('newly copied local');
    h.show();
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.fetchCalls.length, 1);
    assert.deepEqual(h.fetchCalls[0].body, { text: 'newly copied local' });

    // noteRemoteClipboardAction also protects remote-internal copy->paste
    h.setLocalText('other local');
    h.transfer.noteRemoteClipboardAction();
    await flushMicrotasks();
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    assert.equal(h.fetchCalls.length, 1);
  } finally {
    clock.restore();
  }
});

test('echo suppression handles normal echo, intervening remote change, and in-flight echo', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness();

    // Normal echo after POST is suppressed
    h.setLocalText('alpha');
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'alpha' });
    await clock.advance(50);
    assert.equal(h.writeCalls.length, 0);

    // Intervening remote change clears obsolete echoes so re-copying older text on remote is NOT suppressed
    h.setLocalText('beta');
    assert.equal(await h.transfer.syncClipboardBeforePaste(), true);
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'remote-gamma' });
    await clock.advance(50);
    assert.deepEqual(h.writeCalls, ['remote-gamma']);
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'beta' });
    await clock.advance(50);
    assert.deepEqual(h.writeCalls, ['remote-gamma', 'beta']);

    // Echo arriving during an in-flight POST is consumed once and not suppressed a second time
    const postGate = deferred();
    h.setFetchHandler(async () => {
      await postGate.promise;
      return { ok: true, status: 200, async text() { return '{}'; } };
    });
    h.setLocalText('delta');
    const postPromise = h.transfer.syncClipboardBeforePaste();
    await flushMicrotasks();
    // Echo arrives while POST is still in-flight
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'delta' });
    postGate.resolve();
    assert.equal(await postPromise, true);
    await clock.advance(50);
    assert.deepEqual(h.writeCalls, ['remote-gamma', 'beta']);

    // A second remote clipboard-text with 'delta' after POST finished must NOT be suppressed
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'delta' });
    await clock.advance(50);
    assert.deepEqual(h.writeCalls, ['remote-gamma', 'beta', 'delta']);
  } finally {
    clock.restore();
  }
});

test('serialized clipboard.writeText prevents out-of-order overwrites for auto writes and Copy toast', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness();
    const firstWrite = deferred();
    const completedOrder = [];
    let failNext = false;

    h.setWriteHandler(async (text) => {
      if (text === 'first') {
        await firstWrite.promise;
      } else if (failNext) {
        failNext = false;
        throw new Error('NotAllowedError');
      }
      completedOrder.push(text);
    });

    // Trigger 'first', let 25ms timer start writeText('first')
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'first' });
    await clock.advance(30);
    assert.deepEqual(h.writeCalls, ['first']);

    // While 'first' is in flight, 'second' arrives and its 25ms timer fires
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'second' });
    await clock.advance(30);
    // 'second' must wait for 'first' to finish (serialized)
    assert.deepEqual(h.writeCalls, ['first']);

    firstWrite.resolve();
    await flushMicrotasks();
    assert.deepEqual(h.writeCalls, ['first', 'second']);
    assert.deepEqual(completedOrder, ['first', 'second']);

    // Copy toast fallback also routes through serialized write queue
    failNext = true;
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'toast-copy' });
    await clock.advance(30);
    const actionBtn = h.els.get('transferToastAction');
    assert.equal(actionBtn.hidden, false);
    assert.equal(typeof actionBtn.onclick, 'function');

    actionBtn.onclick();
    await flushMicrotasks();
    assert.deepEqual(h.writeCalls, ['first', 'second', 'toast-copy', 'toast-copy']);
    assert.deepEqual(completedOrder, ['first', 'second', 'toast-copy']);
  } finally {
    clock.restore();
  }
});

test('session-switch isolation prevents stale GET, POST, or Copy toast from clobbering session B', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness({ session: { id: 'sess-A' } });

    // 1. Stale GET from session A resolving after switching to session B
    const getGate = deferred();
    h.setFetchHandler(async (url, init) => {
      if ((init?.method || 'GET') === 'GET') {
        await getGate.promise;
        return { ok: true, status: 200, async text() { return JSON.stringify({ text: 'from-A' }); } };
      }
      return { ok: true, status: 200, async text() { return '{}'; } };
    });
    const getPromise = h.transfer.handleRemoteMessage({ type: 'clipboard-text', fetch: true });
    await flushMicrotasks();
    h.setSession({ id: 'sess-B' });
    // Trigger session-B activity so activeSessionKey advances and aborts A's GET
    h.transfer.noteRemoteClipboardAction();
    getGate.resolve();
    await getPromise;
    await clock.advance(50);
    assert.equal(h.writeCalls.length, 0);

    // 2. Stale Copy toast from session B clicked after switching to session C
    h.setWriteHandler(async () => { throw new Error('NotAllowedError'); });
    await h.transfer.handleRemoteMessage({ type: 'clipboard-text', text: 'secret-B' });
    await clock.advance(30);
    const staleToastAction = h.els.get('transferToastAction').onclick;
    assert.equal(typeof staleToastAction, 'function');

    h.writeCalls.length = 0;
    h.setWriteHandler(async () => {});
    h.setSession({ id: 'sess-C' });
    staleToastAction();
    await flushMicrotasks();
    assert.equal(h.writeCalls.length, 0);

    // 3. Stale POST from session C resolving after switching to session D returns false
    const postGate = deferred();
    h.setFetchHandler(async () => {
      await postGate.promise;
      return { ok: true, status: 200, async text() { return '{}'; } };
    });
    h.setLocalText('post-from-C');
    const postPromise = h.transfer.syncClipboardBeforePaste();
    await flushMicrotasks();
    h.setSession({ id: 'sess-D' });
    postGate.resolve();
    assert.equal(await postPromise, false);
  } finally {
    clock.restore();
  }
});

test('large file drop autoPaste stays active with no time cap when idle, yields on stage input or session switch', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness({ session: { id: 'sess-A' } });
    h.setFetchHandler(async (url, init) => {
      if (url.startsWith('/api/drop-target?')) {
        return {
          ok: true,
          status: 200,
          async json() {
            return { kind: 'app', label: 'Files', pasteShortcut: 'Ctrl+V' };
          },
          async text() {
            return JSON.stringify({ kind: 'app', label: 'Files', pasteShortcut: 'Ctrl+V' });
          },
        };
      }
      if (url === '/api/clipboard' && init?.method === 'POST') {
        return {
          ok: true,
          status: 200,
          async text() { return JSON.stringify({ pasted: true }); },
        };
      }
      return { ok: true, status: 200, async text() { return '{}'; } };
    });

    const runDrop = async ({
      uploadDelayMs,
      stageEventAfterMs = null,
      stageEventType = 'pointerdown',
      switchSession = null,
    }) => {
      let finishUpload = null;
      h.setXhrHandler((_rec, complete) => {
        finishUpload = complete;
      });
      h.fetchCalls.length = 0;
      const file = { name: 'clip.mp4', size: 64 * 1024 * 1024, lastModified: 1 };
      h.emitWindow('drop', {
        preventDefault() {},
        clientX: 640,
        clientY: 360,
        target: null,
        dataTransfer: { types: ['Files'], items: [], files: [file] },
      });
      await flushMicrotasks();
      assert.equal(typeof finishUpload, 'function');

      if (stageEventAfterMs !== null) {
        await clock.advance(stageEventAfterMs);
        h.emitStage(stageEventType);
        await clock.advance(uploadDelayMs - stageEventAfterMs);
      } else {
        await clock.advance(uploadDelayMs);
      }
      if (switchSession) {
        h.setSession(switchSession);
      }
      finishUpload();
      await flushMicrotasks();

      const clipPost = h.fetchCalls.find((c) => c.url === '/api/clipboard' && c.method === 'POST');
      assert.ok(clipPost);
      return clipPost.body;
    };

    // 1. 10-minute multi-GB upload with no user interaction on stage -> keeps paste=true + drop coords
    const idleBody = await runDrop({ uploadDelayMs: 600000 });
    assert.equal(idleBody.paste, true);
    assert.equal(idleBody.x, 0.5);
    assert.equal(idleBody.y, 0.5);
    assert.equal(idleBody.display, 'display-1');

    // 2. Upload where user clicks stage mid-upload -> skips paste (clipboard fallback)
    const clickedBody = await runDrop({ uploadDelayMs: 6000, stageEventAfterMs: 3000, stageEventType: 'pointerdown' });
    assert.equal(clickedBody.paste, undefined);
    assert.equal(clickedBody.x, undefined);

    // 3. Upload where user presses a key on stage mid-upload -> skips paste
    const keyedBody = await runDrop({ uploadDelayMs: 6000, stageEventAfterMs: 3000, stageEventType: 'keydown' });
    assert.equal(keyedBody.paste, undefined);

    // 3b. Upload where user scrolls stage mid-upload -> skips paste
    const scrolledBody = await runDrop({ uploadDelayMs: 6000, stageEventAfterMs: 3000, stageEventType: 'wheel' });
    assert.equal(scrolledBody.paste, undefined);

    // 4. Upload where session switches mid-upload -> skips paste
    const switchedBody = await runDrop({ uploadDelayMs: 5000, switchSession: { id: 'sess-B' } });
    assert.equal(switchedBody.paste, undefined);

    // 5. Drop started while session id is null, then switches to sess-B -> skips paste
    h.setSession({ id: null });
    const nullStartBody = await runDrop({ uploadDelayMs: 1000, switchSession: { id: 'sess-B' } });
    assert.equal(nullStartBody.paste, undefined);
  } finally {
    clock.restore();
  }
});

test('tracked file-manager window drop preserves autoPaste across mid-upload click/wheel, yields on session switch', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness({ session: { id: 'sess-A' } });
    let dropTargetResponse = {
      kind: 'app',
      label: 'Folio',
      pasteShortcut: 'Ctrl+V',
      trackWindow: true,
      windowId: '0x55a1b2c3d4e0',
      relX: 320,
      relY: 180,
      winW: 900,
      winH: 600,
    };

    h.setFetchHandler(async (url, init) => {
      if (url.startsWith('/api/drop-target?')) {
        return {
          ok: true,
          status: 200,
          async json() { return dropTargetResponse; },
          async text() { return JSON.stringify(dropTargetResponse); },
        };
      }
      if (url === '/api/clipboard' && init?.method === 'POST') {
        return {
          ok: true,
          status: 200,
          async text() { return JSON.stringify({ pasted: true, dropped: true }); },
        };
      }
      return { ok: true, status: 200, async text() { return '{}'; } };
    });

    const runDrop = async ({
      uploadDelayMs = 4000,
      stageEventAfterMs = null,
      stageEventType = 'pointerdown',
      switchSession = null,
    } = {}) => {
      let finishUpload = null;
      h.setXhrHandler((_rec, complete) => {
        finishUpload = complete;
      });
      h.fetchCalls.length = 0;
      const file = { name: 'movie.mkv', size: 64 * 1024 * 1024, lastModified: 1 };
      h.emitWindow('drop', {
        preventDefault() {},
        clientX: 640,
        clientY: 360,
        target: null,
        dataTransfer: { types: ['Files'], items: [], files: [file] },
      });
      await flushMicrotasks();
      assert.equal(typeof finishUpload, 'function');

      if (stageEventAfterMs !== null) {
        await clock.advance(stageEventAfterMs);
        h.emitStage(stageEventType);
        await clock.advance(uploadDelayMs - stageEventAfterMs);
      } else {
        await clock.advance(uploadDelayMs);
      }
      if (switchSession) {
        h.setSession(switchSession);
      }
      finishUpload();
      await flushMicrotasks();

      const clipPost = h.fetchCalls.find((c) => c.url === '/api/clipboard' && c.method === 'POST');
      assert.ok(clipPost);
      return clipPost.body;
    };

    // 1. Tracked window drop with mid-upload click -> still sends paste=true + windowTrack + interacted=true
    const clickedBody = await runDrop({ stageEventAfterMs: 1500, stageEventType: 'pointerdown' });
    assert.equal(clickedBody.paste, true);
    assert.equal(clickedBody.x, 0.5);
    assert.equal(clickedBody.y, 0.5);
    assert.equal(clickedBody.display, 'display-1');
    assert.equal(clickedBody.windowId, '0x55a1b2c3d4e0');
    assert.equal(clickedBody.relX, 320);
    assert.equal(clickedBody.relY, 180);
    assert.equal(clickedBody.winW, 900);
    assert.equal(clickedBody.winH, 600);
    assert.equal(clickedBody.interacted, true);

    // 2. Tracked window drop with mid-upload wheel -> still sends paste=true + windowTrack + interacted=true
    const wheeledBody = await runDrop({ stageEventAfterMs: 1500, stageEventType: 'wheel' });
    assert.equal(wheeledBody.paste, true);
    assert.equal(wheeledBody.windowId, '0x55a1b2c3d4e0');
    assert.equal(wheeledBody.interacted, true);

    // 3. Tracked window drop with no interaction -> sends interacted=false
    const idleBody = await runDrop();
    assert.equal(idleBody.paste, true);
    assert.equal(idleBody.windowId, '0x55a1b2c3d4e0');
    assert.equal(idleBody.interacted, false);

    // 4. Non-tracked app drop with mid-upload click/wheel -> still omits paste
    dropTargetResponse = { kind: 'app', label: 'Browser', pasteShortcut: 'Ctrl+V' };
    const nonTrackedClick = await runDrop({ stageEventAfterMs: 1500, stageEventType: 'pointerdown' });
    assert.equal(nonTrackedClick.paste, undefined);
    assert.equal(nonTrackedClick.windowId, undefined);
    const nonTrackedWheel = await runDrop({ stageEventAfterMs: 1500, stageEventType: 'wheel' });
    assert.equal(nonTrackedWheel.paste, undefined);

    // 5. Session switch mid-upload still omits paste even for tracked window
    dropTargetResponse = {
      kind: 'app',
      label: 'Folio',
      pasteShortcut: 'Ctrl+V',
      trackWindow: true,
      windowId: '0x55a1b2c3d4e0',
      relX: 320,
      relY: 180,
      winW: 900,
      winH: 600,
    };
    const switchedBody = await runDrop({ switchSession: { id: 'sess-B' } });
    assert.equal(switchedBody.paste, undefined);
    assert.equal(switchedBody.windowId, undefined);
  } finally {
    clock.restore();
  }
});

test('tracked window drop re-probes exact dropNorm when drop moves within 16px of dragover probe', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness({ session: { id: 'sess-A' } });
    const probeUrls = [];
    h.setFetchHandler(async (url, init) => {
      if (url.startsWith('/api/drop-target?')) {
        probeUrls.push(url);
        const qs = new URLSearchParams(url.split('?')[1]);
        const x = Number(qs.get('x'));
        const y = Number(qs.get('y'));
        const resp = {
          kind: 'app',
          label: 'Folio',
          pasteShortcut: 'Ctrl+V',
          trackWindow: true,
          windowId: '0xfolio-exact',
          relX: Math.round(x * 1280) - 100,
          relY: Math.round(y * 720) - 100,
          winW: 900,
          winH: 600,
        };
        return {
          ok: true,
          status: 200,
          async json() { return resp; },
          async text() { return JSON.stringify(resp); },
        };
      }
      if (url === '/api/clipboard' && init?.method === 'POST') {
        return {
          ok: true,
          status: 200,
          async text() { return JSON.stringify({ pasted: true, dropped: true }); },
        };
      }
      return { ok: true, status: 200, async text() { return '{}'; } };
    });

    // Hover triggers dragenter probe at (640, 360) -> relX=540, relY=260
    h.emitWindow('dragenter', {
      preventDefault() {},
      clientX: 640,
      clientY: 360,
      target: null,
      dataTransfer: { types: ['Files'] },
    });
    await flushMicrotasks();
    assert.equal(probeUrls.length, 1);

    // Drop occurs 10 CSS px away at (650, 360) — within 16px stale radius, but trackWindow must re-probe!
    const file = { name: 'exact.bin', size: 1024, lastModified: 1 };
    h.emitWindow('drop', {
      preventDefault() {},
      clientX: 650,
      clientY: 360,
      target: null,
      dataTransfer: { types: ['Files'], items: [], files: [file] },
    });
    await flushMicrotasks(16);

    assert.equal(probeUrls.length, 2);
    const clipPost = h.fetchCalls.find((c) => c.url === '/api/clipboard' && c.method === 'POST');
    assert.ok(clipPost);
    assert.equal(clipPost.body.paste, true);
    assert.equal(clipPost.body.windowId, '0xfolio-exact');
    assert.equal(clipPost.body.relX, 550);
    assert.equal(clipPost.body.relY, 260);
  } finally {
    clock.restore();
  }
});

test('tracked window drop always re-probes even at same pointer position if window moved', async () => {
  const clock = createFakeClock();
  try {
    const h = createClipboardHarness({ session: { id: 'sess-A' } });
    let probeCount = 0;
    h.setFetchHandler(async (url, init) => {
      if (url.startsWith('/api/drop-target?')) {
        probeCount++;
        const winOriginX = probeCount === 1 ? 100 : 220;
        const resp = {
          kind: 'app',
          label: 'Folio',
          pasteShortcut: 'Ctrl+V',
          trackWindow: true,
          windowId: '0xfolio-moved',
          relX: 640 - winOriginX,
          relY: 260,
          winW: 900,
          winH: 600,
        };
        return {
          ok: true,
          status: 200,
          async json() { return resp; },
          async text() { return JSON.stringify(resp); },
        };
      }
      if (url === '/api/clipboard' && init?.method === 'POST') {
        return {
          ok: true,
          status: 200,
          async text() { return JSON.stringify({ pasted: true, dropped: true }); },
        };
      }
      return { ok: true, status: 200, async text() { return '{}'; } };
    });

    h.emitWindow('dragenter', {
      preventDefault() {},
      clientX: 640,
      clientY: 360,
      target: null,
      dataTransfer: { types: ['Files'] },
    });
    await flushMicrotasks();
    assert.equal(probeCount, 1);

    const file = { name: 'same-pos.bin', size: 1024, lastModified: 1 };
    h.emitWindow('drop', {
      preventDefault() {},
      clientX: 640,
      clientY: 360,
      target: null,
      dataTransfer: { types: ['Files'], items: [], files: [file] },
    });
    await flushMicrotasks(16);

    assert.equal(probeCount, 2);
    const clipPost = h.fetchCalls.find((c) => c.url === '/api/clipboard' && c.method === 'POST');
    assert.ok(clipPost);
    assert.equal(clipPost.body.windowId, '0xfolio-moved');
    assert.equal(clipPost.body.relX, 420);
    assert.equal(clipPost.body.relY, 260);
  } finally {
    clock.restore();
  }
});
