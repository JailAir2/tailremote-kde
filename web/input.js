import { installTouchInput } from './input-touch.js';

const modifierBits = {
  ShiftLeft: 1,
  ShiftRight: 1,
  ControlLeft: 2,
  ControlRight: 2,
  AltLeft: 4,
  AltRight: 4,
  MetaLeft: 8,
  MetaRight: 8,
};
const buttonBits = [1, 4, 2];
const clamp = (n) => Math.max(0, Math.min(1, n));
const BIN_MOUSE_MOVE = 0x01;
const BIN_MOUSE_DOWN = 0x02;
const BIN_MOUSE_UP = 0x03;
const BIN_WHEEL = 0x04;
const BIN_KEY_DOWN = 0x05;
const BIN_KEY_UP = 0x06;
const textEncoder = new TextEncoder();
const toU16 = (n) => Math.round(clamp(n) * 65535);

let activeSender = null;
let onReliableChannelClose = null;

export function inputSender(channel, mouseChannel) {
  let pendingMove = null;
  let pendingWheel = null;
  let pointerSeq = 0;
  let lastMoveTime = -Infinity;
  let lastDragMoveTime = -Infinity;
  let lastDragArrivalTime = -Infinity;
  let dragArrivalEmaMs = 12.0;
  let lastSendStart = 0;
  let lastRelSendStart = 0;
  let drainEmaMs = 0;
  let relDrainEmaMs = 0;
  let lastSentX = -1;
  let lastSentY = -1;
  let lastSentMods = -1;
  let lastSentOnReliable = false;
  let unreliableSinceBarrier = false;
  let lastHoverEvent = null;
  let movePaceTimer = 0;
  let wheelPaceTimer = 0;
  let settleMove = null;
  let settleStage = 0;
  let settleTimer = 0;
  let settleDueAt = 0;
  let settleNeedsFlush = false;
  let settleSchedule = null;
  const MOVE_BASE_INTERVAL_MS = 1.95;
  const MOVE_MAX_INTERVAL_MS = 8.0;
  const DRAG_STORM_INTERVAL_MS = 14.0;
  const DRAG_MAX_INTERVAL_MS = 32.0;
  const JUMP_BYPASS_U16 = 1000;
  const WHEEL_MIN_INTERVAL_MS = 8;
  const UNREL_SETTLE_NORMAL_MS = [9, 22, 48, 100, 185];
  const UNREL_SETTLE_JUMP_MS = [4, 12, 28, 70, 160];
  const moveBuf = new ArrayBuffer(10);
  const moveView = new DataView(moveBuf);
  const buttonBuf = new ArrayBuffer(11);
  const buttonView = new DataView(buttonBuf);
  const wheelBuf = new ArrayBuffer(15);
  const wheelView = new DataView(wheelBuf);
  const keyBuf = new ArrayBuffer(260);
  const keyBytes = new Uint8Array(keyBuf);
  const moveChannel = (event) => (!event.buttons && mouseChannel?.readyState === 'open' ? mouseChannel : channel);
  const nextPointerSeq = () => {
    pointerSeq = (pointerSeq + 1) >>> 0;
    if (pointerSeq === 0) pointerSeq = 1;
    return pointerSeq;
  };
  function cancelSettle() {
    if (settleMove && !lastSentOnReliable) {
      lastSentX = -1;
      lastSentY = -1;
    }
    if (settleTimer) {
      clearTimeout(settleTimer);
      settleTimer = 0;
    }
    settleMove = null;
    settleStage = 0;
    settleNeedsFlush = false;
    settleSchedule = null;
  }
  function scheduleSettle(delayMs) {
    if (settleTimer) clearTimeout(settleTimer);
    settleDueAt = performance.now() + delayMs;
    settleTimer = setTimeout(onSettleTimer, delayMs);
  }
  function flushDeferredSettle() {
    if (!settleNeedsFlush || !settleMove || pendingMove) return;
    if (
      mouseChannel?.readyState === 'open' &&
      (mouseChannel.bufferedAmount || 0) === 0 &&
      (channel.bufferedAmount || 0) === 0
    ) {
      settleNeedsFlush = false;
      sendMoveRaw(mouseChannel, settleMove);
    }
  }
  function onSettleTimer() {
    settleTimer = 0;
    if (!settleMove || !settleSchedule || pendingMove) return;
    if (mouseChannel?.readyState !== 'open') {
      cancelSettle();
      return;
    }
    const now = performance.now();
    const wait = settleDueAt - now;
    if (wait > 0.5) {
      settleTimer = setTimeout(onSettleTimer, wait);
      return;
    }
    if (settleStage < settleSchedule.length) {
      if ((mouseChannel.bufferedAmount || 0) === 0 && (channel.bufferedAmount || 0) === 0) {
        settleNeedsFlush = false;
        sendMoveRaw(mouseChannel, settleMove);
      } else {
        settleNeedsFlush = true;
      }
      settleStage++;
      if (settleStage < settleSchedule.length) {
        scheduleSettle(Math.max(1, lastMoveTime + settleSchedule[settleStage] - now));
      } else {
        settleMove = null;
        settleStage = 0;
        settleSchedule = null;
      }
      return;
    }
    cancelSettle();
  }
  function sendMoveRaw(target, event) {
    const ux = toU16(event.x);
    const uy = toU16(event.y);
    const mods = (event.modifiers || 0) & 0xff;
    moveView.setUint8(0, BIN_MOUSE_MOVE);
    moveView.setUint8(1, mods);
    moveView.setUint16(2, ux, true);
    moveView.setUint16(4, uy, true);
    moveView.setUint32(6, nextPointerSeq(), true);
    if (target.bufferedAmount === 0) {
      if (target === mouseChannel) lastSendStart = performance.now();
      else lastRelSendStart = performance.now();
    }
    target.send(moveBuf);
    lastSentX = ux;
    lastSentY = uy;
    lastSentMods = mods;
    lastSentOnReliable = target === channel;
    if (target === mouseChannel) {
      unreliableSinceBarrier = true;
      lastHoverEvent = event;
    } else {
      unreliableSinceBarrier = false;
    }
  }
  function sendMove(target, event) {
    const ux = toU16(event.x);
    const uy = toU16(event.y);
    const mods = (event.modifiers || 0) & 0xff;
    const isReliable = target === channel;
    if (ux === lastSentX && uy === lastSentY && mods === lastSentMods && (!isReliable || lastSentOnReliable)) return;
    const jumped = target === mouseChannel && isLargeJump(event);
    sendMoveRaw(target, event);
    const now = performance.now();
    if (target === mouseChannel) {
      lastMoveTime = now;
      settleMove = event;
      settleStage = 0;
      settleSchedule = jumped ? UNREL_SETTLE_JUMP_MS : UNREL_SETTLE_NORMAL_MS;
      settleDueAt = now + settleSchedule[0];
      if (!settleTimer) {
        settleTimer = setTimeout(onSettleTimer, settleSchedule[0]);
      }
    } else {
      lastDragMoveTime = now;
      cancelSettle();
    }
  }
  function sendButton(event) {
    const ux = toU16(event.x);
    const uy = toU16(event.y);
    const mods = (event.modifiers || 0) & 0xff;
    buttonView.setUint8(0, event.action === 'down' ? BIN_MOUSE_DOWN : BIN_MOUSE_UP);
    buttonView.setUint8(1, mods);
    buttonView.setUint8(2, (event.button || 0) & 0xff);
    buttonView.setUint16(3, ux, true);
    buttonView.setUint16(5, uy, true);
    buttonView.setUint32(7, nextPointerSeq(), true);
    channel.send(buttonBuf);
    lastSentX = ux;
    lastSentY = uy;
    lastSentMods = mods;
    lastSentOnReliable = true;
    unreliableSinceBarrier = false;
  }
  function sendWheel(event) {
    const hasCoords = Number.isFinite(event.x) && Number.isFinite(event.y);
    const flags = (event.pixel === false ? 0 : 1) | (hasCoords ? 2 : 0);
    wheelView.setUint8(0, BIN_WHEEL);
    wheelView.setUint8(1, (event.modifiers || 0) & 0xff);
    wheelView.setUint8(2, flags);
    wheelView.setUint16(3, hasCoords ? toU16(event.x) : 0, true);
    wheelView.setUint16(5, hasCoords ? toU16(event.y) : 0, true);
    wheelView.setFloat32(7, event.dx || 0, true);
    wheelView.setFloat32(11, event.dy || 0, true);
    channel.send(wheelBuf);
    if (hasCoords) {
      lastSentX = -1;
      lastSentY = -1;
      lastSentOnReliable = false;
    }
  }
  function sendKey(event) {
    const { written } = textEncoder.encodeInto(event.code, keyBytes.subarray(4, 259));
    if (written === 0) return;
    keyBytes[0] = event.action === 'down' ? BIN_KEY_DOWN : BIN_KEY_UP;
    keyBytes[1] = (event.modifiers || 0) & 0xff;
    keyBytes[2] = event.repeat ? 1 : 0;
    keyBytes[3] = written;
    channel.send(keyBytes.subarray(0, 4 + written));
  }
  channel.bufferedAmountLowThreshold = 0;
  if (mouseChannel) mouseChannel.bufferedAmountLowThreshold = 0;
  function canSendMove(target) {
    if (target.readyState !== 'open') return false;
    if (target === mouseChannel) {
      return (target.bufferedAmount || 0) === 0 && (channel.bufferedAmount || 0) === 0;
    }
    return (target.bufferedAmount || 0) === 0;
  }
  function moveIntervalMs(isReliable) {
    if (isReliable) {
      const drain = Math.max(drainEmaMs, relDrainEmaMs);
      const bp = drain <= 0.6 ? MOVE_BASE_INTERVAL_MS : Math.min(DRAG_MAX_INTERVAL_MS, Math.max(MOVE_BASE_INTERVAL_MS, drain * 5.0));
      if (dragArrivalEmaMs >= 5.5) return bp;
      const stormT = Math.min(1, (5.5 - dragArrivalEmaMs) / 1.5);
      const storm = MOVE_BASE_INTERVAL_MS + stormT * (DRAG_STORM_INTERVAL_MS - MOVE_BASE_INTERVAL_MS);
      return Math.max(bp, storm);
    }
    if (drainEmaMs <= 0.6) return MOVE_BASE_INTERVAL_MS;
    return Math.min(MOVE_MAX_INTERVAL_MS, Math.max(MOVE_BASE_INTERVAL_MS, drainEmaMs * 2.2));
  }
  function isLargeJump(event) {
    if (lastSentX < 0) return true;
    const dx = toU16(event.x) - lastSentX;
    const dy = toU16(event.y) - lastSentY;
    return dx * dx + dy * dy >= JUMP_BYPASS_U16 * JUMP_BYPASS_U16;
  }
  function flushMove(force = false) {
    if (!pendingMove) return;
    const target = moveChannel(pendingMove);
    if (target.readyState !== 'open') return;
    if (!force && !canSendMove(target)) return;
    const isReliable = target !== mouseChannel;
    const now = performance.now();
    const elapsed = now - (isReliable ? lastDragMoveTime : lastMoveTime);
    const interval = moveIntervalMs(isReliable);
    if (!force && elapsed + 0.05 < interval && (isReliable || !isLargeJump(pendingMove))) {
      if (!movePaceTimer) {
        movePaceTimer = setTimeout(() => {
          movePaceTimer = 0;
          flushMove();
        }, Math.max(0.5, interval - elapsed));
      }
      return;
    }
    if (movePaceTimer) {
      clearTimeout(movePaceTimer);
      movePaceTimer = 0;
    }
    const ev = pendingMove;
    pendingMove = null;
    sendMove(target, ev);
  }
  function flushWheel(force = false) {
    if (!pendingWheel || channel.readyState !== 'open') return;
    if (!force && (channel.bufferedAmount || 0) > 0) return;
    if (wheelPaceTimer) {
      clearTimeout(wheelPaceTimer);
      wheelPaceTimer = 0;
    }
    const ev = pendingWheel;
    pendingWheel = null;
    sendWheel(ev);
  }
  channel.onbufferedamountlow = () => {
    if (lastRelSendStart > 0) {
      const dt = Math.min(32, Math.max(0, performance.now() - lastRelSendStart));
      const alpha = dt < relDrainEmaMs ? 0.5 : 0.2;
      relDrainEmaMs = relDrainEmaMs * (1 - alpha) + dt * alpha;
      lastRelSendStart = 0;
    }
    if (channel.readyState === 'open') {
      flushWheel();
      flushMove();
      flushDeferredSettle();
    }
  };
  if (typeof channel.addEventListener === 'function') {
    channel.addEventListener('close', () => {
      lastRelSendStart = 0;
      cancelPending();
      if (activeSender === sender) {
        activeSender = null;
        onReliableChannelClose?.();
      }
    });
  }
  if (mouseChannel) {
    const onMouseClose = () => {
      cancelSettle();
      lastSendStart = 0;
      if (pendingMove && channel.readyState === 'open') {
        flushMove();
      } else {
        clearMovePending();
      }
    };
    if (typeof mouseChannel.addEventListener === 'function') {
      mouseChannel.addEventListener('close', onMouseClose);
    } else {
      mouseChannel.onclose = onMouseClose;
    }
    mouseChannel.onbufferedamountlow = () => {
      if (lastSendStart > 0) {
        const dt = Math.min(8, Math.max(0, performance.now() - lastSendStart));
        const alpha = dt < drainEmaMs ? 0.5 : 0.2;
        drainEmaMs = drainEmaMs * (1 - alpha) + dt * alpha;
        lastSendStart = 0;
      }
      if (mouseChannel.readyState === 'open') {
        flushMove();
        flushDeferredSettle();
      }
    };
  }
  function clearMovePending() {
    pendingMove = null;
    if (movePaceTimer) {
      clearTimeout(movePaceTimer);
      movePaceTimer = 0;
    }
  }
  function flushOrClearMove() {
    cancelSettle();
    if (pendingMove?.buttons) {
      flushMove(true);
    } else {
      clearMovePending();
    }
  }
  function flushMoveReliable() {
    cancelSettle();
    if (pendingMove) {
      const ev = pendingMove;
      clearMovePending();
      if (channel.readyState === 'open') {
        sendMove(channel, ev);
      }
      return;
    }
    clearMovePending();
    if (unreliableSinceBarrier && lastHoverEvent && channel.readyState === 'open') {
      sendMoveRaw(channel, lastHoverEvent);
    }
  }
  function cancelPending() {
    clearMovePending();
    pendingWheel = null;
    if (wheelPaceTimer) {
      clearTimeout(wheelPaceTimer);
      wheelPaceTimer = 0;
    }
    cancelSettle();
  }
  const sender = (event) => {
    if (channel.readyState === 'open') activeSender = sender;
    if (event.type === 'pointer' && event.action === 'move') {
      const target = moveChannel(event);
      if (target.readyState !== 'open') return false;
      if (pendingWheel) flushWheel(true);
      if (event.buttons) {
        const now = performance.now();
        if (lastDragArrivalTime > -Infinity) {
          const dt = Math.min(50, Math.max(0, now - lastDragArrivalTime));
          const alpha = dt < dragArrivalEmaMs ? 0.5 : 0.25;
          dragArrivalEmaMs = dragArrivalEmaMs * (1 - alpha) + dt * alpha;
        }
        lastDragArrivalTime = now;
      }
      if (pendingMove && pendingMove.buttons && (pendingMove.buttons !== event.buttons || pendingMove.modifiers !== event.modifiers)) {
        flushMove(true);
      }
      pendingMove = event;
      flushMove();
      return true;
    }
    if (channel.readyState !== 'open') return false;
    if (event.type === 'wheel') {
      flushMoveReliable();
      if (
        pendingWheel &&
        pendingWheel.modifiers === event.modifiers &&
        (pendingWheel.pixel !== false) === (event.pixel !== false)
      ) {
        pendingWheel = { ...event, dx: pendingWheel.dx + event.dx, dy: pendingWheel.dy + event.dy };
      } else {
        flushWheel(true);
        pendingWheel = event;
      }
      if ((channel.bufferedAmount || 0) === 0) {
        flushWheel();
      } else if (!wheelPaceTimer) {
        wheelPaceTimer = setTimeout(() => {
          wheelPaceTimer = 0;
          flushWheel();
        }, WHEEL_MIN_INTERVAL_MS);
      }
    } else if (event.type === 'pointer' && (event.action === 'down' || event.action === 'up')) {
      flushOrClearMove();
      if (event.action === 'down') {
        lastDragMoveTime = -Infinity;
        lastDragArrivalTime = -Infinity;
        dragArrivalEmaMs = 12.0;
      }
      flushWheel(true);
      sendButton(event);
    } else if (
      event.type === 'key' &&
      (event.action === 'down' || event.action === 'up') &&
      typeof event.code === 'string' &&
      event.code.length > 0 &&
      event.code.length <= 255
    ) {
      flushMoveReliable();
      flushWheel(true);
      sendKey(event);
    } else {
      flushMoveReliable();
      flushWheel(true);
      channel.send(JSON.stringify(event));
    }
    return true;
  };
  sender.cancelPending = cancelPending;
  activeSender = sender;
  return sender;
}

export function installInput({ stage, zoom, touchViewer, touchCursor, softKeyboard, send, cancelPending, mode, onBeforePaste, onRemoteClipboardAction }) {
  const rawTransmit = send;
  let wireButtons = 0;
  function transmit(event) {
    const ok = rawTransmit(event);
    if (event?.type === 'pointer') {
      if (ok === false) {
        if (event.action === 'down' || event.action === 'up') wireButtons = 0;
      } else if (event.action === 'down') {
        wireButtons |= buttonBits[event.button] || 0;
      } else if (event.action === 'up') {
        wireButtons &= ~(buttonBits[event.button] || 0);
      }
    }
    return ok;
  }
  let pendingInput = null;
  let inputGeneration = 0;
  let queuedMove = null;
  function enqueue(command) {
    if (!pendingInput) {
      const result = command();
      if (!result?.then) return result;
      pendingInput = result;
    } else {
      const generation = inputGeneration;
      pendingInput = pendingInput.then(() => {
        if (generation === inputGeneration) return command();
      });
    }
    const tail = pendingInput;
    tail.finally(() => { if (pendingInput === tail) pendingInput = null; });
  }
  send = (event) => {
    if (pendingInput && event.type === 'pointer' && event.action === 'move') {
      if (
        queuedMove &&
        queuedMove.event.buttons === event.buttons &&
        queuedMove.event.modifiers === event.modifiers
      ) {
        queuedMove.event = event;
      } else {
        const slot = { event };
        queuedMove = slot;
        enqueue(() => {
          if (queuedMove === slot) queuedMove = null;
          transmit(slot.event);
        });
      }
      return;
    }
    queuedMove = null;
    enqueue(() => transmit(event));
  };
  function paste(command, payloadPromise, onCancel) {
    const generation = inputGeneration;
    const prev = pendingInput;
    const ready = (async () => {
      if (prev) await prev;
      const payload = payloadPromise ? await payloadPromise : undefined;
      if (generation !== inputGeneration) return { cancelled: true };
      return payload;
    })();
    let syncPromise;
    try {
      syncPromise = Promise.resolve(onBeforePaste(ready)).catch(() => false);
    } catch {
      syncPromise = Promise.resolve(false);
    }
    enqueue(async () => {
      await ready;
      let proceed;
      try { proceed = await syncPromise; } catch { proceed = false; }
      if (generation === inputGeneration && proceed !== false) command();
      else if (generation === inputGeneration) onCancel?.();
    });
  }
  function mimeToExt(type) {
    const sub = String(type || '').toLowerCase().split('/')[1]?.split(';')[0]?.split('+')[0] || '';
    if (sub === 'jpeg') return 'jpg';
    if (/^[a-z0-9]+$/.test(sub)) return sub;
    return 'png';
  }
  const hasHtmlMedia = (html) => /<(?:img|svg|picture|canvas|video|object)\b|data:image\//i.test(html);
  function extractClipboardData(dt) {
    if (!dt) return { kind: 'empty' };
    const rawFiles = Array.from(dt.files || []);
    if (!rawFiles.length && dt.items) {
      for (const item of dt.items) {
        if (item.kind === 'file') {
          const f = item.getAsFile();
          if (f) rawFiles.push(f);
        }
      }
    }
    if (rawFiles.length) {
      const ts = Date.now();
      const files = rawFiles.map((file, i) => {
        if (file.name && file.name.trim()) return file;
        const ext = mimeToExt(file.type);
        const suffix = rawFiles.length > 1 ? `-${i + 1}` : '';
        return new File([file], `clipboard-${ts}${suffix}.${ext}`, {
          type: file.type,
          lastModified: file.lastModified,
        });
      });
      return { kind: 'files', files };
    }
    const html = dt.getData('text/html');
    const text = dt.getData('text/plain');
    if (html && (hasHtmlMedia(html) || !text)) return { kind: 'html', html, text };
    if (text) return { kind: 'text', text };
    return { kind: 'empty' };
  }
  let pendingPaste = null;
  function clearPendingPaste() {
    if (!pendingPaste) return;
    const entry = pendingPaste;
    pendingPaste = null;
    clearTimeout(entry.timer);
    entry.resolve(undefined);
  }
  const state = {
    pos: { x: 0.5, y: 0.5 },
    buttons: 0,
    latched: new Set(),
  };
  let lastClick = { button: -1, count: 0 };
  const held = new Set();
  const wireHeld = new Set();
  const pendingModReleases = new Map();
  const { latched } = state;
  let onModifiersChange = null;
  function wireModMask() {
    let mask = 0;
    for (const code of wireHeld) mask |= modifierBits[code] || 0;
    return mask;
  }
  function emitKey(action, code, flags = 0, repeat = false) {
    if (!code || code === 'Unidentified') return false;
    const bit = modifierBits[code] || 0;
    const caps = flags & 16;
    if (action === 'up') {
      if (!wireHeld.has(code)) return false;
      wireHeld.delete(code);
      const outMods = wireModMask() | caps;
      const ok = transmit({ type: 'key', action: 'up', code, modifiers: outMods, repeat: false });
      if (ok === false) {
        wireHeld.clear();
        return false;
      }
      return true;
    }
    const outMods = (bit ? (wireModMask() | bit) : (wireModMask() | (flags & 0x0f))) | caps;
    const ok = transmit({ type: 'key', action: 'down', code, modifiers: outMods, repeat: Boolean(repeat) });
    if (ok === false) {
      wireHeld.clear();
      return false;
    }
    wireHeld.add(code);
    return true;
  }
  function modifiers(event) {
    let flags =
      (event?.shiftKey ? 1 : 0) |
      (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) |
      (event?.metaKey ? 8 : 0) |
      (event?.getModifierState?.('CapsLock') ? 16 : 0);
    for (const code of latched) flags |= modifierBits[code];
    return flags;
  }
  function eventModifiers(event) {
    return (
      (event?.shiftKey ? 1 : 0) |
      (event?.ctrlKey ? 2 : 0) |
      (event?.altKey ? 4 : 0) |
      (event?.metaKey ? 8 : 0) |
      (event?.getModifierState?.('CapsLock') ? 16 : 0)
    );
  }
  function key(action, code, flags = 0, repeat = false) {
    queuedMove = null;
    enqueue(() => emitKey(action, code, flags, repeat));
  }
  function consumeLatched() {
    if (!latched.size) return [];
    const codes = [...latched];
    latched.clear();
    for (const c of codes) pendingModReleases.set(c, (pendingModReleases.get(c) || 0) + 1);
    onModifiersChange?.();
    return codes;
  }
  function releaseLatchedCodes(codes, emit) {
    const active = [];
    for (const c of codes) {
      const n = pendingModReleases.get(c) || 0;
      if (!n) continue;
      if (n === 1) pendingModReleases.delete(c);
      else pendingModReleases.set(c, n - 1);
      if (!held.has(c)) active.push(c);
    }
    for (const c of active) {
      emit('up', c, 0);
    }
  }
  function clearLatched() {
    const codes = consumeLatched();
    if (!codes.length) return;
    releaseLatchedCodes(codes, (action, code, flags) => key(action, code, flags));
  }
  function keyTap(code) {
    key('down', code, 0);
    key('up', code, 0);
    if (latched.size && !modifierBits[code]) clearLatched();
  }
  function toggleModifier(code) {
    if (!modifierBits[code]) return;
    if (latched.has(code)) {
      latched.delete(code);
      if (!held.has(code)) key('up', code, 0);
    } else {
      latched.add(code);
      key('down', code, 0);
    }
    onModifiersChange?.();
  }
  function pointAt(clientX, clientY, crop = false) {
    const frame = zoom.frame;
    if (!frame) return null;
    const { viewport } = zoom;
    if (!crop && (clientX < viewport.left || clientX >= viewport.left + viewport.width ||
                  clientY < viewport.top || clientY >= viewport.top + viewport.height)) return null;
    const x = (clientX - frame.left) / frame.width,
      y = (clientY - frame.top) / frame.height;
    if (!crop && (x < 0 || x > 1 || y < 0 || y > 1)) return null;
    return { x: clamp(x), y: clamp(y) };
  }
  function pointer(action, button, flags = 0, detail = 0) {
    if (action === 'down') {
      const now = performance.now();
      const frame = zoom.frame;
      const adjacent =
        frame &&
        Math.abs(lastClick.x - state.pos.x) * frame.width < 5 &&
        Math.abs(lastClick.y - state.pos.y) * frame.height < 5;
      const count =
        detail ||
        (lastClick.button === button && now - lastClick.at < 480 && adjacent
          ? Math.min(3, lastClick.count + 1)
          : 1);
      lastClick = { ...state.pos, button, count, at: now };
      state.buttons |= buttonBits[button];
    } else if (action === 'up') {
      state.buttons &= ~buttonBits[button];
    }
    const event = {
      type: 'pointer',
      action,
      ...state.pos,
      button,
      buttons: state.buttons,
      clickCount: detail || lastClick.count || 1,
      modifiers: flags,
    };
    send(event);
    renderCursor();
  }

  // Mouse events supply the OS multi-click count. Keep a drag active across the video edges.
  stage.addEventListener('mousedown', (event) => {
    const p = pointAt(event.clientX, event.clientY);
    if (!p || event.button > 2) return;
    event.preventDefault();
    stage.focus({ preventScroll: true });
    state.pos = p;
    pointer('down', event.button, modifiers(event), event.detail);
  });
  window.addEventListener('mousemove', (event) => {
    updateHudAvoidance(event.clientX, event.clientY);
    if (!state.buttons && !stage.contains(event.target)) return;
    const p = pointAt(event.clientX, event.clientY, Boolean(state.buttons));
    if (!p) return;
    state.pos = p;
    pointer('move', 0, modifiers(event));
  });
  document.addEventListener('mouseleave', () => clearHudAvoidance());
  window.addEventListener('mouseup', (event) => {
    if (!(state.buttons & buttonBits[event.button])) return;
    state.pos = pointAt(event.clientX, event.clientY, true) || state.pos;
    pointer('up', event.button, modifiers(event), event.detail);
  });
  stage.addEventListener('contextmenu', (event) => event.preventDefault());
  let pinch, pinchTimer;
  function changePinch(point, amount) {
    if (!pinch) send({ type: 'magnify', phase: 'begin', ...point, amount: 0 });
    pinch = point;
    if (amount && Number.isFinite(amount)) send({ type: 'magnify', phase: 'change', ...point, amount });
  }
  function endPinch() {
    if (pinch) send({ type: 'magnify', phase: 'end', ...pinch, amount: 0 });
    pinch = null;
    clearTimeout(pinchTimer);
  }

  // Safari reports the scale since the start; macOS expects each step.
  let scale = 1;
  stage.addEventListener('gesturestart', (event) => {
    event.preventDefault();
    if (isTouchGestureActive()) return;
    const point = pointAt(event.clientX, event.clientY);
    if (!point) return;
    scale = 1;
    changePinch(point, 0);
  });
  stage.addEventListener('gesturechange', (event) => {
    event.preventDefault();
    if (isTouchGestureActive() || !pinch) return;
    changePinch(pointAt(event.clientX, event.clientY, true) || pinch, event.scale / scale - 1);
    scale = event.scale;
  });
  stage.addEventListener('gestureend', (event) => {
    event.preventDefault();
    if (!pinch) return;
    endPinch();
  });

  stage.addEventListener(
    'wheel',
    (event) => {
      if (event.defaultPrevented) return;
      if (event.ctrlKey) event.preventDefault();
      const p = pointAt(event.clientX, event.clientY);
      if (!p) return;
      event.preventDefault();
      const unit = event.deltaMode === 1 ? 16 : event.deltaMode === 2 ? stage.clientHeight : 1;
      if (event.ctrlKey) {
        const rawExp = (-event.deltaY * unit) / 100;
        const exp = Number.isFinite(rawExp) ? Math.max(-4, Math.min(4, rawExp)) : 0;
        changePinch(p, Math.expm1(exp));
        clearTimeout(pinchTimer);
        pinchTimer = setTimeout(endPinch, 120);
        return;
      }
      send({
        type: 'wheel',
        ...p,
        dx: event.deltaX * unit,
        dy: event.deltaY * unit,
        modifiers: modifiers(event),
      });
    },
    { passive: false },
  );

  function hardwareKey(event) {
    if (!event.code || event.code === 'Unidentified') return;
    const down = event.type === 'keydown';
    const imeBlocked = event.isComposing || (event.keyCode === 229 && event.key !== 'Dead');
    if (imeBlocked && (down || (!held.has(event.code) && !wireHeld.has(event.code)))) return;
    if (down && !event.repeat && onBeforePaste && event.code === 'KeyV' &&
        ((event.metaKey && !event.shiftKey) || event.ctrlKey) && !event.altKey) {
      const mods = eventModifiers(event);
      held.add(event.code);
      clearPendingPaste();
      let resolvePaste;
      const payloadPromise = new Promise((resolve) => { resolvePaste = resolve; });
      const entry = {
        resolve(payload) {
          if (pendingPaste === entry) pendingPaste = null;
          clearTimeout(entry.timer);
          resolvePaste(payload);
        },
        timer: setTimeout(() => entry.resolve(undefined), 80),
      };
      pendingPaste = entry;
      paste(
        () => emitKey('down', 'KeyV', mods, false),
        payloadPromise,
        () => { held.delete('KeyV'); },
      );
      return;
    }
    if (down && !event.repeat && onRemoteClipboardAction &&
        (event.code === 'KeyC' || event.code === 'KeyX') &&
        ((event.metaKey && !event.shiftKey) || event.ctrlKey) && !event.altKey) {
      enqueue(() => onRemoteClipboardAction());
    }
    event.preventDefault();
    if (down) {
      held.add(event.code);
    } else {
      held.delete(event.code);
      if (latched.delete(event.code)) onModifiersChange?.();
    }
    key(down ? 'down' : 'up', event.code, eventModifiers(event), event.repeat);
  }
  stage.addEventListener('keydown', hardwareKey);
  stage.addEventListener('keyup', hardwareKey);
  window.addEventListener('paste', (event) => {
    if (!onBeforePaste || !pendingPaste) return;
    if (document.activeElement !== stage && !stage.contains(document.activeElement)) return;
    event.preventDefault();
    pendingPaste.resolve(extractClipboardData(event.clipboardData));
  });

  const {
    renderCursor,
    updateHudAvoidance,
    clearHudAvoidance,
    moveTrackpad,
    cancelGesture,
    cancelSoftKeyboard,
    isTouchGestureActive,
    openSoftKeyboard,
    closeSoftKeyboard,
    isSoftKeyboardOpen,
  } = installTouchInput({
    stage,
    zoom,
    touchViewer,
    touchCursor,
    softKeyboard,
    mode,
    state,
    modifiers,
    pointAt,
    pointer,
    send,
    transmit,
    emitKey,
    enqueue,
    paste,
    keyTap,
    clearLatched,
    consumeLatched,
    releaseLatchedCodes,
    onBeforePaste,
    onRemoteClipboardAction,
  });

  function releaseAll() {
    cancelPending?.();
    rawTransmit.cancelPending?.();
    cancelSoftKeyboard();
    inputGeneration++;
    clearPendingPaste();
    pendingInput = null;
    queuedMove = null;
    endPinch();
    const hadLatched = latched.size > 0;
    for (const code of [...wireHeld]) emitKey('up', code, 0);
    held.clear();
    wireHeld.clear();
    latched.clear();
    pendingModReleases.clear();
    if (hadLatched) onModifiersChange?.();
    const buttonsToRelease = wireButtons | state.buttons;
    for (let button = 0; button < buttonBits.length; button++)
      if (buttonsToRelease & buttonBits[button]) pointer('up', button);
    state.buttons = 0;
    wireButtons = 0;
    cancelGesture();
  }
  function resetOnChannelClose() {
    cancelPending?.();
    rawTransmit.cancelPending?.();
    cancelSoftKeyboard();
    inputGeneration++;
    clearPendingPaste();
    pendingInput = null;
    queuedMove = null;
    endPinch();
    const hadLatched = latched.size > 0;
    held.clear();
    wireHeld.clear();
    latched.clear();
    pendingModReleases.clear();
    if (hadLatched) onModifiersChange?.();
    state.buttons = 0;
    wireButtons = 0;
    cancelGesture();
  }
  onReliableChannelClose = resetOnChannelClose;
  // Release device state on deactivation; modifier-up can go to another window.
  window.addEventListener('blur', () => releaseAll({ cancelPaste: true }));
  stage.addEventListener('blur', () => releaseAll({ cancelPaste: true }));
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) releaseAll({ cancelPaste: true });
  });
  return {
    releaseAll,
    openSoftKeyboard,
    closeSoftKeyboard,
    isSoftKeyboardOpen,
    getAnchorClientY() {
      const { frame } = zoom;
      return frame ? frame.top + state.pos.y * frame.height : null;
    },
    keyTap,
    keyCombo(modCode, keyCode) {
      const bit = modifierBits[modCode] || 0;
      const consumed = consumeLatched();
      const combo = () => {
        const pressed = !wireHeld.has(modCode);
        if (pressed) emitKey('down', modCode, 0);
        emitKey('down', keyCode, 0);
        emitKey('up', keyCode, 0);
        if (pressed) emitKey('up', modCode, 0);
        if (consumed.length) releaseLatchedCodes(consumed, emitKey);
      };
      if (onBeforePaste && keyCode === 'KeyV' && (bit === 2 || bit === 8)) {
        paste(combo, undefined, () => {
          if (consumed.length) releaseLatchedCodes(consumed, emitKey);
        });
      }
      else if (onRemoteClipboardAction && (keyCode === 'KeyC' || keyCode === 'KeyX') && (bit === 2 || bit === 8)) {
        enqueue(() => {
          onRemoteClipboardAction();
          combo();
        });
      } else enqueue(combo);
    },
    toggleModifier,
    clearLatched,
    hasModifier: (code) => latched.has(code),
    set onModifiersChange(fn) {
      onModifiersChange = fn;
    },
    showCursor() {
      if (zoom.frame) {
        moveTrackpad(0, 0);
        pointer('move', 0, modifiers());
      } else {
        renderCursor();
      }
    },
    syncCursor() {
      renderCursor();
    },
    mouseButtonDown(button) {
      if (!zoom.frame) return;
      moveTrackpad(0, 0);
      if (!(state.buttons & buttonBits[button])) pointer('down', button, modifiers());
    },
    mouseButtonUp(button) {
      if (state.buttons & buttonBits[button]) pointer('up', button, modifiers());
    },
    dragTrackpad(dx, dy) {
      if (!zoom.frame) return;
      moveTrackpad(dx, dy);
      pointer('move', 0, modifiers());
    },
    scroll(dx, dy) {
      if (!zoom.frame) return;
      send({ type: 'wheel', ...state.pos, dx, dy, modifiers: modifiers() });
    },
  };
}
