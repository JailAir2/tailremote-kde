import test from 'node:test';
import assert from 'node:assert/strict';
import { inputSender, installInput } from '../web/input.js';
import { trackpadGain } from '../web/input-touch.js';
import { installMobileUI } from '../web/mobile-ui.js';

function createStageHarness(extraOpts = {}) {
  const listeners = new Map();
  const add = (map, type, fn) => {
    if (!map.has(type)) map.set(type, new Set());
    map.get(type).add(fn);
  };
  const emit = (map, type, event) => {
    for (const fn of map.get(type) ?? []) fn(event);
  };

  globalThis.window = {
    innerWidth: 1280,
    innerHeight: 720,
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.document = {
    hidden: false,
    activeElement: null,
    getElementById: () => null,
    addEventListener() {},
    removeEventListener() {},
  };
  globalThis.requestAnimationFrame = (cb) => setTimeout(cb, 0);
  globalThis.cancelAnimationFrame = (id) => clearTimeout(id);

  const stage = {
    style: {},
    classList: { toggle() {}, add() {}, remove() {} },
    addEventListener: (type, fn) => add(listeners, type, fn),
    removeEventListener() {},
    setPointerCapture() {},
    releasePointerCapture() {},
    hasPointerCapture: () => false,
    focus() {},
    contains: () => false,
    getBoundingClientRect: () => ({ left: 0, top: 0, width: 1280, height: 720 }),
  };

  const sent = [];
  const input = installInput({
    stage,
    zoom: {
      frame: { left: 0, top: 0, width: 1280, height: 720 },
      viewport: { left: 0, top: 0, right: 1280, bottom: 720, width: 1280, height: 720 },
      scale: 1,
      isZoomed: false,
      view: { scale: 1, frame: { left: 0, top: 0, width: 1280, height: 720 } },
      clientToRemote: () => ({ x: 0.5, y: 0.5 }),
      clientToFrame: () => ({ x: 0.5, y: 0.5 }),
    },
    touchViewer: false,
    touchCursor: null,
    softKeyboard: { addEventListener() {}, focus() {}, blur() {}, value: '' },
    send: (msg) => sent.push(msg),
    mode: () => 'direct',
    ...extraOpts,
  });

  function dispatchKey(type, props) {
    let prevented = false;
    const event = {
      type,
      code: '',
      key: '',
      keyCode: 0,
      isComposing: false,
      repeat: false,
      shiftKey: false,
      ctrlKey: false,
      altKey: false,
      metaKey: false,
      preventDefault() { prevented = true; },
      ...props,
    };
    emit(listeners, type, event);
    return { prevented };
  }

  return { sent, input, dispatchKey };
}

test('hardwareKey forwards Chromium dead keys (keyCode 229, key === "Dead")', () => {
  const { sent, dispatchKey } = createStageHarness();

  const down = dispatchKey('keydown', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });
  const up = dispatchKey('keyup', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });

  assert.equal(down.prevented, true);
  assert.equal(up.prevented, true);
  assert.deepEqual(sent.map((e) => [e.type, e.action, e.code]), [
    ['key', 'down', 'Quote'],
    ['key', 'up', 'Quote'],
  ]);
});

test('hardwareKey drops CJK IME Process/isComposing keydowns but never drops held keyup', () => {
  const { sent, dispatchKey } = createStageHarness();

  // IME Process keydown is ignored
  dispatchKey('keydown', { code: 'KeyA', key: 'Process', keyCode: 229, isComposing: false });
  // isComposing keydown is ignored
  dispatchKey('keydown', { code: 'KeyB', key: 'b', keyCode: 66, isComposing: true });
  assert.equal(sent.length, 0);

  // Press normally, then release while keyCode===229 / isComposing===true -> must still send keyup
  dispatchKey('keydown', { code: 'Quote', key: 'Dead', keyCode: 229, isComposing: false });
  dispatchKey('keyup', { code: 'Quote', key: 'Process', keyCode: 229, isComposing: true });

  assert.deepEqual(sent.map((e) => [e.type, e.action, e.code]), [
    ['key', 'down', 'Quote'],
    ['key', 'up', 'Quote'],
  ]);
});

test('inputSender encodes IntlBackslash, IntlRo, and IntlYen into binary key frames', () => {
  const frames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      frames.push(new Uint8Array(data));
    },
  };
  const send = inputSender(channel);
  const decoder = new TextDecoder();

  for (const code of ['IntlBackslash', 'IntlRo', 'IntlYen']) {
    send({ type: 'key', action: 'down', code, modifiers: 1, repeat: false });
    send({ type: 'key', action: 'up', code, modifiers: 0, repeat: false });
  }

  assert.equal(frames.length, 6);
  const decoded = frames.map((f) => ({
    tag: f[0],
    mods: f[1],
    repeat: f[2],
    len: f[3],
    code: decoder.decode(f.subarray(4)),
  }));
  assert.deepEqual(decoded, [
    { tag: 0x05, mods: 1, repeat: 0, len: 13, code: 'IntlBackslash' },
    { tag: 0x06, mods: 0, repeat: 0, len: 13, code: 'IntlBackslash' },
    { tag: 0x05, mods: 1, repeat: 0, len: 6, code: 'IntlRo' },
    { tag: 0x06, mods: 0, repeat: 0, len: 6, code: 'IntlRo' },
    { tag: 0x05, mods: 1, repeat: 0, len: 7, code: 'IntlYen' },
    { tag: 0x06, mods: 0, repeat: 0, len: 7, code: 'IntlYen' },
  ]);
});

test('trackpadGain scales smoothly by frame width while preserving micro-move precision', () => {
  // Portrait phone (<= 450px): always 1.0 regardless of swipe speed
  assert.equal(trackpadGain(390, 0), 1);
  assert.equal(trackpadGain(390, 2), 1);
  assert.equal(trackpadGain(390, 15), 1);
  assert.equal(trackpadGain(450, 20), 1);

  // Large screen / zoomed (1100px): micro-move stays 1.0, fast swipe reaches 1.45
  assert.equal(trackpadGain(1100, 2), 1);
  assert.equal(trackpadGain(1100, 3), 1);
  assert.equal(trackpadGain(1100, 15), 1.45);
  assert.equal(trackpadGain(1600, 20), 1.45);

  // Mid-size screen (775px): fast swipe hits midpoint 1.225
  assert.equal(trackpadGain(775, 15), 1.225);

  // Zero delta and non-finite inputs: 1.0 and never NaN
  assert.equal(trackpadGain(1100, 0), 1);
  assert.equal(trackpadGain(NaN, 0), 1);
  assert.equal(trackpadGain(390, NaN), 1);
});

test('dragTrackpad moves cursor and emits pointer move with held button state', () => {
  const { sent, input } = createStageHarness();

  input.mouseButtonDown(0);
  input.dragTrackpad(10, 5);
  input.mouseButtonUp(0);

  assert.deepEqual(
    sent.map((e) => [e.type, e.action, e.buttons]),
    [
      ['pointer', 'down', 1],
      ['pointer', 'move', 1],
      ['pointer', 'up', 0],
    ],
  );
  assert.ok(sent[1].x > sent[0].x);
  assert.ok(sent[1].y > sent[0].y);
});

test('mouse dock button hold-and-slide enforces 3px deadzone and drags smoothly', () => {
  function makeButton(mouseBtn) {
    const listeners = new Map();
    const classes = new Set();
    const captured = new Set();
    return {
      dataset: { mouseBtn: String(mouseBtn) },
      classList: {
        add: (c) => classes.add(c),
        remove: (c) => classes.delete(c),
        contains: (c) => classes.has(c),
      },
      setPointerCapture: (id) => captured.add(id),
      releasePointerCapture: (id) => captured.delete(id),
      hasPointerCapture: (id) => captured.has(id),
      addEventListener(type, fn) {
        if (!listeners.has(type)) listeners.set(type, []);
        listeners.get(type).push(fn);
      },
      dispatch(type, props) {
        const event = { preventDefault() {}, stopPropagation() {}, ...props };
        for (const fn of listeners.get(type) ?? []) fn(event);
      },
    };
  }

  const leftBtn = makeButton(0);
  const rightBtn = makeButton(2);
  const dockClasses = new Set();
  const dockProps = new Map();
  const dockStyle = {
    transform: '',
    transition: '',
    setProperty: (k, v) => dockProps.set(k, v),
  };
  const noopEl = {
    hidden: true,
    style: { setProperty() {} },
    setAttribute() {},
    addEventListener() {},
    querySelectorAll: () => [],
  };
  const byId = {
    mouseDock: {
      ...noopEl,
      style: dockStyle,
      classList: {
        add: (c) => dockClasses.add(c),
        remove: (c) => dockClasses.delete(c),
        contains: (c) => dockClasses.has(c),
      },
      querySelectorAll: () => [leftBtn, rightBtn],
    },
    dockKeyboard: { ...noopEl },
    mouseButton: { ...noopEl },
    keyBar: { ...noopEl },
    softKeyboard: { ...noopEl },
    keyboardButton: { ...noopEl },
  };
  globalThis.window = { innerWidth: 390, innerHeight: 844, addEventListener() {}, removeEventListener() {} };
  globalThis.document = { getElementById: (id) => byId[id] ?? null };

  const calls = [];
  installMobileUI({
    touchViewer: true,
    zoom: {},
    input: {
      mouseButtonDown: (code) => calls.push(['down', code]),
      mouseButtonUp: (code) => calls.push(['up', code]),
      dragTrackpad: (dx, dy) => calls.push(['drag', dx, dy]),
      showCursor() {},
      syncCursor() {},
      isSoftKeyboardOpen: () => false,
      openSoftKeyboard() {},
      closeSoftKeyboard() {},
    },
    getHost: () => null,
    getPrefs: () => ({ touch: 'trackpad' }),
    save() {},
    closePanel() {},
  });

  // Normal click with <3px jitter never calls dragTrackpad or drifts mouseDock
  leftBtn.dispatch('pointerdown', { pointerId: 1, clientX: 100, clientY: 200 });
  leftBtn.dispatch('pointermove', { pointerId: 1, clientX: 102, clientY: 201 }); // hypot ~2.24 < 3
  leftBtn.dispatch('pointerup', { pointerId: 1, clientX: 102, clientY: 201 });
  assert.deepEqual(calls, [
    ['down', 0],
    ['up', 0],
  ]);
  assert.equal(dockClasses.has('dragging'), false);
  assert.equal(dockStyle.transform, '');

  // Hold-and-slide >=3px drags incrementally, applies bounded rubber-band drift, and springs back on release
  calls.length = 0;
  rightBtn.dispatch('pointerdown', { pointerId: 7, clientX: 50, clientY: 50 });
  rightBtn.dispatch('pointermove', { pointerId: 99, clientX: 90, clientY: 90 });
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: 53, clientY: 54 }); // hypot 5 >= 3
  assert.equal(dockClasses.has('dragging'), true);
  assert.equal(dockStyle.transition, 'none');
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: 60, clientY: 52 });
  const txUp = parseFloat(dockProps.get('--dock-tx'));
  const tyDown = parseFloat(dockProps.get('--dock-ty'));
  assert.ok(txUp > 0 && txUp <= 14);
  assert.ok(tyDown > 0 && tyDown <= 2);
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: -500, clientY: -500 }); // extreme drag bounded
  assert.ok(Math.abs(parseFloat(dockProps.get('--dock-tx'))) <= 14);
  assert.ok(parseFloat(dockProps.get('--dock-ty')) >= -6 && parseFloat(dockProps.get('--dock-ty')) < 0);
  rightBtn.dispatch('pointercancel', { pointerId: 7 });
  assert.equal(dockClasses.has('dragging'), false);
  assert.equal(dockProps.get('--dock-tx'), '0px');
  assert.equal(dockProps.get('--dock-ty'), '0px');
  assert.equal(dockStyle.transition, 'transform 0.28s cubic-bezier(0.22, 1, 0.36, 1)');
  assert.equal(dockStyle.transform, '');
  rightBtn.dispatch('pointermove', { pointerId: 7, clientX: 70, clientY: 60 }); // after release: ignored
  assert.deepEqual(calls, [
    ['down', 2],
    ['drag', 3, 4],
    ['drag', 7, -2],
    ['drag', -560, -552],
    ['up', 2],
  ]);
});

test('hardwareKey triggers clipboard sync for Ctrl+Shift+C/V and ignores Meta+Shift+C/V', async () => {
  let pasteCount = 0;
  let copyCount = 0;
  const { dispatchKey } = createStageHarness({
    onBeforePaste: async () => { pasteCount++; },
    onRemoteClipboardAction: async () => { copyCount++; },
  });

  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyC', ctrlKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyX', ctrlKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyV', metaKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyC', metaKey: true, shiftKey: true });
  dispatchKey('keydown', { code: 'KeyV', ctrlKey: true, altKey: true });
  dispatchKey('keydown', { code: 'KeyC', ctrlKey: true, altKey: true });
  dispatchKey('keydown', { code: 'KeyV', metaKey: true });
  dispatchKey('keydown', { code: 'KeyC', metaKey: true });

  await new Promise((resolve) => setTimeout(resolve, 120));
  assert.equal(pasteCount, 2);
  assert.equal(copyCount, 3);
});

test('inputSender keeps drag moves on reliable channel and flushes pending drag move before mouse-up', () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'down', button: 0, buttons: 1, x: 0.2, y: 0.2, modifiers: 0 });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 1, x: 0.25, y: 0.25, modifiers: 0 });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 1, x: 0.4, y: 0.4, modifiers: 0 });
  send({ type: 'pointer', action: 'up', button: 0, buttons: 0, x: 0.4, y: 0.4, modifiers: 0 });

  assert.equal(unrelFrames.length, 0);
  assert.deepEqual(
    relFrames.map((f) => f[0]),
    [0x02, 0x01, 0x01, 0x03],
  );
  const viewLastMove = new DataView(relFrames[2].buffer, relFrames[2].byteOffset, relFrames[2].byteLength);
  assert.equal(viewLastMove.getUint16(2, true), Math.round(0.4 * 65535));
  assert.equal(viewLastMove.getUint16(4, true), Math.round(0.4 * 65535));
});

test('inputSender flushes coalesced wheel before discrete keydown under backpressure', () => {
  const relFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 128,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel);

  send({ type: 'wheel', x: 0.5, y: 0.5, dx: 0, dy: 40, modifiers: 0 });
  send({ type: 'wheel', x: 0.5, y: 0.5, dx: 0, dy: 60, modifiers: 0 });
  assert.equal(relFrames.length, 0);

  send({ type: 'key', action: 'down', code: 'ControlLeft', modifiers: 2, repeat: false });
  assert.deepEqual(
    relFrames.map((f) => f[0]),
    [0x04, 0x05],
  );
  const wheelView = new DataView(relFrames[0].buffer, relFrames[0].byteOffset, relFrames[0].byteLength);
  assert.equal(wheelView.getFloat32(11, true), 100);
});

test('inputSender cancels hover tail-settle schedule on wheel event', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);

  send({ type: 'wheel', x: 0.8, y: 0.8, dx: 0, dy: 30, modifiers: 0 });
  assert.deepEqual(
    relFrames.map((f) => f[0]),
    [0x01, 0x04],
  );

  await new Promise((resolve) => setTimeout(resolve, 40));
  assert.equal(unrelFrames.length, 1);
});

test('inputSender flushes pending drag move before key and JSON control boundaries', () => {
  const relFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(typeof data === 'string' ? data : new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel);

  send({ type: 'pointer', action: 'down', button: 0, buttons: 1, x: 0.1, y: 0.1, modifiers: 1 });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 1, x: 0.2, y: 0.2, modifiers: 1 });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 1, x: 0.3, y: 0.3, modifiers: 1 });
  send({ type: 'key', action: 'up', code: 'ShiftLeft', modifiers: 0, repeat: false });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 1, x: 0.4, y: 0.4, modifiers: 0 });
  send({ type: 'magnify', phase: 'begin', x: 0.4, y: 0.4, amount: 0 });

  assert.deepEqual(
    relFrames.map((f) => (typeof f === 'string' ? 'json' : f[0])),
    [0x02, 0x01, 0x01, 0x06, 0x01, 'json'],
  );
  const beforeKeyView = new DataView(relFrames[2].buffer, relFrames[2].byteOffset, relFrames[2].byteLength);
  assert.equal(beforeKeyView.getUint16(2, true), Math.round(0.3 * 65535));
  const beforeJsonView = new DataView(relFrames[4].buffer, relFrames[4].byteOffset, relFrames[4].byteLength);
  assert.equal(beforeJsonView.getUint16(2, true), Math.round(0.4 * 65535));
});

test('inputSender cancels hover tail-settle schedule on key and JSON control boundaries', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(typeof data === 'string' ? data : new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 1 });
  assert.equal(unrelFrames.length, 1);
  send({ type: 'key', action: 'up', code: 'ShiftLeft', modifiers: 0, repeat: false });
  await new Promise((resolve) => setTimeout(resolve, 40));
  assert.equal(unrelFrames.length, 1);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.3, y: 0.3, modifiers: 0 });
  assert.equal(unrelFrames.length, 2);
  send({ type: 'magnify', phase: 'end', x: 0.3, y: 0.3, amount: 0 });
  await new Promise((resolve) => setTimeout(resolve, 40));
  assert.equal(unrelFrames.length, 2);
});

test('inputSender flushes pending wheel before emitting a newer pointer move', () => {
  const order = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 128,
    send(data) {
      const bytes = new Uint8Array(data.slice ? data.slice(0) : data);
      order.push(['rel', bytes[0]]);
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      const bytes = new Uint8Array(data.slice ? data.slice(0) : data);
      order.push(['unrel', bytes[0]]);
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'wheel', x: 0.2, y: 0.2, dx: 0, dy: 50, modifiers: 0 });
  assert.equal(order.length, 0);

  channel.bufferedAmount = 0;
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.8, y: 0.8, modifiers: 0 });
  assert.deepEqual(order, [
    ['rel', 0x04],
    ['unrel', 0x01],
  ]);
});

test('inputSender flushes queued hover move reliably before key and JSON boundaries', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(typeof data === 'string' ? data : new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 1 });
  mouseChannel.bufferedAmount = 16;
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.21, y: 0.21, modifiers: 1 });
  assert.equal(unrelFrames.length, 1);

  send({ type: 'key', action: 'up', code: 'ShiftLeft', modifiers: 0, repeat: false });
  mouseChannel.bufferedAmount = 0;
  mouseChannel.onbufferedamountlow?.();
  await new Promise((resolve) => setTimeout(resolve, 20));
  assert.equal(unrelFrames.length, 1);
  assert.deepEqual(
    relFrames.map((f) => (typeof f === 'string' ? 'json' : f[0])),
    [0x01, 0x06],
  );
  const moveView = new DataView(relFrames[0].buffer, relFrames[0].byteOffset, relFrames[0].byteLength);
  assert.equal(moveView.getUint16(2, true), Math.round(0.21 * 65535));
  assert.equal(moveView.getUint8(1), 1);
});

test('inputSender does not deduplicate reliable move against prior unreliable move at same coordinates', () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.5, y: 0.5, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 0);

  mouseChannel.readyState = 'closed';
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.5, y: 0.5, modifiers: 0 });
  assert.equal(relFrames.length, 1);
  assert.equal(relFrames[0][0], 0x01);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.5, y: 0.5, modifiers: 0 });
  assert.equal(relFrames.length, 1);
});

test('inputSender invalidates move dedup cache on wheel with coordinates for both move(B) and move(A)->wheel(B)->move(A)', async () => {
  const frames = [];
  const channel = { readyState: 'open', bufferedAmount: 0, send(d) { frames.push(new Uint8Array(d.slice ? d.slice(0) : d)[0]); } };
  const send = inputSender(channel);
  send({ type: 'wheel', x: 0.8, y: 0.8, dx: 0, dy: 40, modifiers: 0 });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.8, y: 0.8, modifiers: 0 });
  send({ type: 'wheel', x: 0.2, y: 0.2, dx: 0, dy: 20, modifiers: 0 });
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.8, y: 0.8, modifiers: 0 });
  await new Promise((resolve) => setTimeout(resolve, 25));
  assert.deepEqual(frames, [0x04, 0x01, 0x04, 0x01]);
});

test('inputSender emits reliable move barrier with strictly newer seq before wheel and key after unreliable hover and settle', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(d) {
      relFrames.push(new Uint8Array(d.slice ? d.slice(0) : d));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(d) {
      unrelFrames.push(new Uint8Array(d.slice ? d.slice(0) : d));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 1 });
  await new Promise((resolve) => setTimeout(resolve, 15));
  assert.ok(unrelFrames.length >= 2);
  const lastUnrel = unrelFrames[unrelFrames.length - 1];
  const lastUnrelSeq = new DataView(lastUnrel.buffer, lastUnrel.byteOffset, lastUnrel.byteLength).getUint32(6, true);

  send({ type: 'wheel', x: 0.8, y: 0.8, dx: 0, dy: 40, modifiers: 0 });
  assert.deepEqual(
    relFrames.map((f) => f[0]),
    [0x01, 0x04],
  );
  const wheelBarrierSeq = new DataView(relFrames[0].buffer, relFrames[0].byteOffset, relFrames[0].byteLength).getUint32(6, true);
  assert.ok(wheelBarrierSeq > lastUnrelSeq);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.4, y: 0.4, modifiers: 0 });
  const hoverAfterWheel = unrelFrames[unrelFrames.length - 1];
  const hoverAfterWheelSeq = new DataView(hoverAfterWheel.buffer, hoverAfterWheel.byteOffset, hoverAfterWheel.byteLength).getUint32(6, true);
  send({ type: 'key', action: 'down', code: 'KeyA', modifiers: 0, repeat: false });
  assert.deepEqual(
    relFrames.map((f) => f[0]),
    [0x01, 0x04, 0x01, 0x05],
  );
  const keyBarrierSeq = new DataView(relFrames[2].buffer, relFrames[2].byteOffset, relFrames[2].byteLength).getUint32(6, true);
  assert.ok(keyBarrierSeq > hoverAfterWheelSeq);
  send.cancelPending();
});

test('inputSender flushes queued hover move reliably before coordinate-free wheel', () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(d) {
      relFrames.push(new Uint8Array(d.slice ? d.slice(0) : d));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(d) {
      unrelFrames.push(new Uint8Array(d.slice ? d.slice(0) : d));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  mouseChannel.bufferedAmount = 16;
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.7, y: 0.7, modifiers: 0 });
  send({ type: 'wheel', dx: 0, dy: 50, modifiers: 0 });

  assert.equal(unrelFrames.length, 1);
  assert.deepEqual(
    relFrames.map((f) => f[0]),
    [0x01, 0x04],
  );
  const view = new DataView(relFrames[0].buffer, relFrames[0].byteOffset, relFrames[0].byteLength);
  assert.equal(view.getUint16(2, true), Math.round(0.7 * 65535));
  assert.equal(view.getUint16(4, true), Math.round(0.7 * 65535));
});

test('inputSender flushes queued hover move to reliable channel when mouseChannel closes', () => {
  const relFrames = [];
  const unrelFrames = [];
  const closeListeners = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(d) {
      relFrames.push(new Uint8Array(d.slice ? d.slice(0) : d));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    addEventListener(type, fn) {
      if (type === 'close') closeListeners.push(fn);
    },
    send(d) {
      unrelFrames.push(new Uint8Array(d.slice ? d.slice(0) : d));
    },
  };
  const send = inputSender(channel, mouseChannel);

  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  mouseChannel.bufferedAmount = 16;
  send({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.6, y: 0.6, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 0);

  mouseChannel.readyState = 'closed';
  for (const fn of closeListeners) fn();
  assert.equal(relFrames.length, 1);
  assert.equal(relFrames[0][0], 0x01);
  const view = new DataView(relFrames[0].buffer, relFrames[0].byteOffset, relFrames[0].byteLength);
  assert.equal(view.getUint16(2, true), Math.round(0.6 * 65535));
  assert.equal(view.getUint16(4, true), Math.round(0.6 * 65535));
});

test('releaseAll cancels pending paced moves, wheels, and settle timers on inputSender', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const sender = inputSender(channel, mouseChannel);
  const { input } = createStageHarness({ send: sender });

  sender({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  sender({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.205, y: 0.205, modifiers: 0 });
  channel.bufferedAmount = 64;
  sender({ type: 'wheel', x: 0.2, y: 0.2, dx: 0, dy: 20, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
  assert.equal(relFrames[0][0], 0x01);

  input.releaseAll({ cancelPaste: true });
  channel.bufferedAmount = 0;
  channel.onbufferedamountlow?.();
  mouseChannel.onbufferedamountlow?.();
  await new Promise((resolve) => setTimeout(resolve, 40));

  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
});

test('releaseAll cancels pending sender timers through production wrapper callback', async () => {
  const relFrames = [];
  const unrelFrames = [];
  const channel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      relFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const mouseChannel = {
    readyState: 'open',
    bufferedAmount: 0,
    send(data) {
      unrelFrames.push(new Uint8Array(data.slice ? data.slice(0) : data));
    },
  };
  const current = { sendInput: inputSender(channel, mouseChannel) };
  const { input } = createStageHarness({
    send: (data) => current?.sendInput(data) ?? false,
    cancelPending: () => current?.sendInput.cancelPending?.(),
  });

  current.sendInput({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.2, y: 0.2, modifiers: 0 });
  current.sendInput({ type: 'pointer', action: 'move', button: 0, buttons: 0, x: 0.205, y: 0.205, modifiers: 0 });
  channel.bufferedAmount = 64;
  current.sendInput({ type: 'wheel', x: 0.2, y: 0.2, dx: 0, dy: 20, modifiers: 0 });
  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
  assert.equal(relFrames[0][0], 0x01);

  input.releaseAll({ cancelPaste: true });
  channel.bufferedAmount = 0;
  channel.onbufferedamountlow?.();
  mouseChannel.onbufferedamountlow?.();
  await new Promise((resolve) => setTimeout(resolve, 40));

  assert.equal(unrelFrames.length, 1);
  assert.equal(relFrames.length, 1);
});
