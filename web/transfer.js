import { api } from './api.js';
import { localizeError, localizeUnexpectedResponse, t } from './i18n.js';

const $ = (id) => document.getElementById(id);

const MAX_CONCURRENT_UPLOADS = 2;
const SMALL_FILE_THRESHOLD = 5 * 1024 * 1024;
const TINY_JOB_MAX_BYTES = 10 * 1024 * 1024;
const TINY_JOB_MAX_FILES = 5;
const QUEUE_PROMOTE_MS = 500;
const DONE_AUTO_DISMISS_MS = 4000;
const DROP_PROBE_THROTTLE_MS = 130;
const DROP_PROBE_MOVE_PX = 12;
const DROP_STALE_PX = 16;
const DROP_FINAL_PROBE_TIMEOUT_MS = 280;

function formatBytes(bytes) {
  const n = Number(bytes) || 0;
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + ' MB';
  return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
}

function formatSpeed(bps) {
  if (!Number.isFinite(bps) || bps <= 0) return '';
  return formatBytes(bps) + '/s';
}

function formatEta(sec) {
  if (!Number.isFinite(sec) || sec <= 0) return '';
  const s = Math.max(1, Math.round(sec));
  if (s < 60) return t('transfer.etaSeconds', { s });
  return t('transfer.etaMinutes', { m: Math.floor(s / 60), s: s % 60 });
}

function makeTransferId() {
  return `tr-${Date.now().toString(36)}-${Math.random().toString(36).slice(2, 8)}`;
}

async function readAllDirectoryEntries(dirEntry) {
  const reader = dirEntry.createReader();
  const entries = [];
  while (true) {
    const batch = await new Promise((resolve, reject) => reader.readEntries(resolve, reject));
    if (!batch || batch.length === 0) break;
    entries.push(...batch);
  }
  return entries;
}

async function walkEntry(entry, prefix, topLevel, isTopDir, out) {
  if (entry.isFile) {
    const file = await new Promise((resolve, reject) => entry.file(resolve, reject));
    const relPath = prefix ? `${prefix}/${entry.name}` : (file.name || entry.name || 'file');
    out.push({
      isDir: false,
      file,
      name: file.name || entry.name || 'file',
      relPath,
      topLevel,
      isTopDir,
      size: Number(file.size) || 0,
      uploadedBytes: 0,
      status: 'pending',
    });
    return;
  }
  if (entry.isDirectory) {
    const children = await readAllDirectoryEntries(entry);
    const nextPrefix = prefix ? `${prefix}/${entry.name}` : entry.name;
    if (children.length === 0) {
      out.push({
        isDir: true,
        file: null,
        name: entry.name || 'folder',
        relPath: nextPrefix,
        topLevel,
        isTopDir: true,
        size: 0,
        uploadedBytes: 0,
        status: 'pending',
      });
      return;
    }
    for (const child of children) {
      await walkEntry(child, nextPrefix, topLevel, true, out);
    }
  }
}

async function collectDroppedItems(entries, fallbackFiles) {
  const items = [];
  const topLevelNames = [];
  if (entries.length > 0) {
    for (const entry of entries) {
      const name = entry.name || 'file';
      const isDir = Boolean(entry.isDirectory);
      topLevelNames.push({ name, isDir });
      try {
        await walkEntry(entry, '', name, isDir, items);
      } catch {}
    }
    return { items, topLevelNames };
  }

  const seenTop = new Set();
  for (const file of fallbackFiles) {
    const relPath = file.webkitRelativePath || file.name || 'file';
    const slash = relPath.indexOf('/');
    const isTopDir = slash > 0;
    const topLevel = isTopDir ? relPath.slice(0, slash) : relPath;
    if (!seenTop.has(topLevel)) {
      seenTop.add(topLevel);
      topLevelNames.push({ name: topLevel, isDir: isTopDir });
    }
    items.push({
      file,
      relPath,
      topLevel,
      isTopDir,
      size: Number(file.size) || 0,
      uploadedBytes: 0,
      status: 'pending',
    });
  }
  return { items, topLevelNames };
}

export function installTransfer({ stage, zoom, getCurrent, getDisplay, getHostName }) {
  let toastTimer = null;
  let toastHideTimer = null;
  let lastLocalSig = null;
  let remoteOwnsClipboard = false;
  let leftSinceRemoteOwnership = false;
  let remoteClipboardVersion = 0;
  let localSnapshot = Promise.resolve();
  let clipboardGetInFlight = null;
  let clipboardGetDirty = false;
  let clipboardGetAbort = null;
  let clipboardPostChain = Promise.resolve();
  let clipboardPostInFlight = 0;
  let clipboardPostSessionKey = null;
  let inFlightPostSig = null;
  let inFlightPostEchoConsumed = false;
  const pendingEchoes = [];
  let pendingRemoteAfterPost = false;
  let pendingRemoteAfterPostSessionKey = null;
  let pendingRemoteAfterPostVersion = 0;
  let clipboardWriteInFlight = null;
  let clipboardWriteTimer = null;
  let pendingClipboardWrite = null;
  let lastSessionKey = null;

  function isPostInFlightFor(sessKey) {
    return clipboardPostInFlight > 0 && clipboardPostSessionKey === sessKey;
  }

  function prunePendingEchoes(now = performance.now()) {
    for (let i = pendingEchoes.length - 1; i >= 0; i--) {
      if (pendingEchoes[i].expiresAt <= now) pendingEchoes.splice(i, 1);
    }
  }

  function clearPendingEchoes() {
    pendingEchoes.length = 0;
  }

  function expectPostEcho(sig) {
    if (!sig) return;
    const now = performance.now();
    prunePendingEchoes(now);
    pendingEchoes.push({ sig, expiresAt: now + 500 });
    if (pendingEchoes.length > 16) pendingEchoes.shift();
  }

  function consumeExpectedEcho(sig, sessKey) {
    if (isPostInFlightFor(sessKey) && !inFlightPostEchoConsumed && sig === inFlightPostSig) {
      inFlightPostEchoConsumed = true;
      return true;
    }
    const now = performance.now();
    prunePendingEchoes(now);
    const idx = pendingEchoes.findIndex((entry) => entry.sig === sig);
    if (idx !== -1) {
      pendingEchoes.splice(idx, 1);
      return true;
    }
    return false;
  }

  function cancelPendingClipboardWrite() {
    if (clipboardWriteTimer) {
      clearTimeout(clipboardWriteTimer);
      clipboardWriteTimer = null;
    }
    pendingClipboardWrite = null;
  }

  function drainClipboardWrites() {
    if (clipboardWriteInFlight) return clipboardWriteInFlight;
    const run = (async () => {
      while (pendingClipboardWrite && !clipboardWriteTimer) {
        const next = pendingClipboardWrite;
        pendingClipboardWrite = null;
        await applyRemoteClipboardText(next.text, next.version, next.sessKey);
      }
    })();
    clipboardWriteInFlight = run;
    run.finally(() => {
      if (clipboardWriteInFlight === run) {
        clipboardWriteInFlight = null;
        if (pendingClipboardWrite && !clipboardWriteTimer) {
          void drainClipboardWrites();
        }
      }
    });
    return run;
  }

  async function flushPendingClipboardWrite(sessKey) {
    if (clipboardWriteTimer) {
      clearTimeout(clipboardWriteTimer);
      clipboardWriteTimer = null;
    }
    if (
      pendingClipboardWrite &&
      (pendingClipboardWrite.sessKey !== sessKey || pendingClipboardWrite.version !== remoteClipboardVersion)
    ) {
      pendingClipboardWrite = null;
    }
    if (clipboardWriteInFlight || pendingClipboardWrite) {
      await drainClipboardWrites();
    }
  }

  function sessionKey(sess) {
    if (!sess) return null;
    return sess.id !== undefined ? sess.id : sess;
  }

  function activeSessionKey() {
    const key = sessionKey(typeof getCurrent === 'function' ? getCurrent() : null);
    if (key !== lastSessionKey) {
      lastSessionKey = key;
      remoteClipboardVersion++;
      remoteOwnsClipboard = false;
      leftSinceRemoteOwnership = false;
      cancelPendingClipboardWrite();
      clearPendingEchoes();
      inFlightPostEchoConsumed = false;
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
    }
    return key;
  }

  const jobs = [];
  let nextJobId = 0;
  let activeUploads = 0;
  let queueCollapsed = false;
  let renderScheduled = false;
  let stageInteractionSeq = 0;

  const noteStageInteraction = () => {
    stageInteractionSeq++;
  };
  stage?.addEventListener?.('pointerdown', noteStageInteraction, { capture: true, passive: true });
  stage?.addEventListener?.('keydown', noteStageInteraction, { capture: true, passive: true });
  stage?.addEventListener?.('wheel', noteStageInteraction, { capture: true, passive: true });

  const queueEl = $('transferQueue');
  const queueTitleEl = $('transferQueueTitle');
  const queueListEl = $('transferQueueList');
  const queueToggleEl = $('transferQueueToggle');

  window.addEventListener('blur', () => {
    if (remoteOwnsClipboard) leftSinceRemoteOwnership = true;
  });
  document.addEventListener('visibilitychange', () => {
    if (document.hidden && remoteOwnsClipboard) leftSinceRemoteOwnership = true;
  });

  const hasHtmlMedia = (html) => /<(?:img|svg|picture|canvas|video|object)\b|data:image\//i.test(html);
  const textSig = (text) => `text:${text.length}:${text}`;
  const htmlSig = (html, text) => `html:${html.length}:${html}|${text.length}:${text}`;
  const filesSig = (files) => 'files:' + files.map((f) => `${f.name}:${f.size}:${f.lastModified}`).join('|');

  function mimeToExt(type) {
    const sub = String(type || '').toLowerCase().split('/')[1]?.split(';')[0]?.split('+')[0] || '';
    if (sub === 'jpeg') return 'jpg';
    if (/^[a-z0-9]+$/.test(sub)) return sub;
    return 'png';
  }

  async function imageSig(blob, type) {
    const head = new Uint8Array(await blob.slice(0, 64).arrayBuffer());
    const tail = new Uint8Array(await blob.slice(Math.max(0, blob.size - 64)).arrayBuffer());
    let hex = '';
    for (const b of head) hex += b.toString(16).padStart(2, '0');
    hex += ':';
    for (const b of tail) hex += b.toString(16).padStart(2, '0');
    return `image:${type}:${blob.size}:${hex}`;
  }

  async function readLocalClipboard() {
    if (!navigator.clipboard) return null;
    try {
      if (navigator.clipboard.read) {
        const items = await navigator.clipboard.read();
        for (const item of items) {
          const imgType =
            item.types.find((type) => type === 'image/png') ||
            item.types.find((type) => type === 'image/jpeg') ||
            item.types.find((type) => type.startsWith('image/'));
          if (imgType) {
            const blob = await item.getType(imgType);
            const ext = mimeToExt(imgType);
            const file = new File([blob], `clipboard-${Date.now()}.${ext}`, { type: imgType });
            return { kind: 'files', files: [file], sig: await imageSig(blob, imgType) };
          }
        }
        for (const item of items) {
          if (item.types.includes('text/html')) {
            const html = await (await item.getType('text/html')).text();
            let text = '';
            if (item.types.includes('text/plain')) {
              text = await (await item.getType('text/plain')).text();
            } else if (navigator.clipboard.readText) {
              try { text = await navigator.clipboard.readText(); } catch {}
            }
            if (html && (hasHtmlMedia(html) || !text)) {
              return { kind: 'html', html, text, sig: htmlSig(html, text) };
            }
          }
        }
      }
      const text = await navigator.clipboard.readText();
      if (text) return { kind: 'text', text, sig: textSig(text) };
      return { kind: 'empty', sig: '' };
    } catch {
      return null;
    }
  }

  function hideTransferToast() {
    clearTimeout(toastTimer);
    clearTimeout(toastHideTimer);
    const toast = $('transferToast');
    if (toast.hidden) return;
    toast.classList.remove('visible');
    toastHideTimer = setTimeout(() => {
      toast.hidden = true;
      $('transferToastAction').hidden = true;
      $('transferToastAction').onclick = null;
    }, 230);
  }

  function showTransferToast(text, { actionLabel, onAction, autoHideMs } = {}) {
    clearTimeout(toastTimer);
    clearTimeout(toastHideTimer);
    $('transferToastText').textContent = text;
    const action = $('transferToastAction');
    if (actionLabel && onAction) {
      action.textContent = actionLabel;
      action.hidden = false;
      action.onclick = () => {
        onAction();
      };
    } else {
      action.hidden = true;
      action.onclick = null;
    }
    const toast = $('transferToast');
    if (toast.hidden) {
      toast.hidden = false;
      void toast.offsetWidth;
    }
    toast.classList.add('visible');
    if (autoHideMs) {
      toastTimer = setTimeout(hideTransferToast, autoHideMs);
    }
  }

  $('transferToastDismiss').onclick = () => hideTransferToast();

  if (queueToggleEl) {
    queueToggleEl.onclick = () => {
      queueCollapsed = !queueCollapsed;
      queueEl.classList.toggle('collapsed', queueCollapsed);
      queueToggleEl.setAttribute('aria-expanded', String(!queueCollapsed));
      queueToggleEl.setAttribute('aria-label', queueCollapsed ? t('transfer.expand') : t('transfer.collapse'));
    };
  }

  function destinationBadgeLabel(job) {
    if (job.destination === 'folder' && job.targetLabel) return job.targetLabel;
    if (job.destination === 'desktop') return t('drop.desktop.title');
    if (job.destination === 'clipboard') return job.autoPaste?.appLabel || t('drop.clipboard.title');
    return t('drop.downloads.title');
  }

  function destinationDoneLabel(job) {
    if (job.destination === 'folder' && job.targetLabel) return t('transfer.savedToFolder', { name: job.targetLabel });
    if (job.destination === 'desktop') return t('transfer.savedToDesktop');
    if (job.destination === 'clipboard') return t('transfer.copiedToClipboard');
    return t('transfer.savedToDownloads');
  }

  function jobSummaryName(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1) {
      return roots[0].isDir ? `${roots[0].name}/` : roots[0].name;
    }
    return t('transfer.fileCount', { count: job.items.length });
  }

  function jobTitle(job) {
    const roots = job.topLevelNames;
    if (roots.length === 1 && !roots[0].isDir && job.items.length === 1) {
      return roots[0].name;
    }
    if (roots.length === 1 && roots[0].isDir) {
      return t('transfer.folderProgress', {
        name: roots[0].name,
        done: job.completedFiles,
        total: job.items.length,
      });
    }
    return t('transfer.multiProgress', {
      count: roots.length,
      done: job.completedFiles,
      total: job.items.length,
    });
  }

  function toastDoneMessage(job) {
    const summary = jobSummaryName(job);
    if (job.destination === 'folder' && job.targetLabel) {
      return t('transfer.toastSavedFolder', { name: job.targetLabel, summary });
    }
    if (job.destination === 'desktop') return t('transfer.toastSavedDesktop', { summary });
    if (job.destination === 'clipboard') {
      if (job.autoPaste) {
        if (job.pasted) return t('transfer.toastPastedInto', { name: job.autoPaste.appLabel, summary });
        return t('transfer.toastPasteManual', { shortcut: job.autoPaste.pasteShortcut || 'Ctrl+V' });
      }
      return t('transfer.toastCopiedClipboard', { summary });
    }
    return t('transfer.toastSavedDownloads', { summary });
  }

  function removeJob(job) {
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    const idx = jobs.indexOf(job);
    if (idx !== -1) jobs.splice(idx, 1);
    scheduleRenderQueue();
  }

  function cancelJob(job) {
    if (job.status === 'committing') return;
    if (job.status !== 'queued' && job.status !== 'running') {
      removeJob(job);
      return;
    }
    clearTimeout(job.queueTimer);
    clearTimeout(job.dismissTimer);
    job.status = 'cancelled';
    for (const item of job.items) {
      if (item.status === 'pending') item.status = 'cancelled';
    }
    for (const xhr of Array.from(job.xhrs)) {
      try { xhr.abort(); } catch {}
    }
    job.xhrs.clear();
    scheduleRenderQueue();
    pumpScheduler();
  }

  function scheduleRenderQueue() {
    if (renderScheduled) return;
    renderScheduled = true;
    requestAnimationFrame(() => {
      renderScheduled = false;
      renderQueue();
    });
  }

  function renderQueue() {
    if (!queueEl || !queueListEl) return;
    const visible = jobs.filter((j) => j.showInQueue);
    if (visible.length === 0) {
      queueEl.hidden = true;
      queueListEl.textContent = '';
      return;
    }
    queueEl.hidden = false;
    const activeCount = visible.filter((j) => j.status === 'running' || j.status === 'committing').length;
    queueTitleEl.textContent = activeCount > 0
      ? t('transfer.queueTitle', { active: activeCount })
      : t('transfer.queueDone');

    const frag = document.createDocumentFragment();
    for (const job of visible) {
      const row = document.createElement('div');
      row.className = `tqRow status-${job.status}`;

      const top = document.createElement('div');
      top.className = 'tqTop';

      const badge = document.createElement('span');
      badge.className = `tqBadge dest-${job.destination}`;
      badge.textContent = destinationBadgeLabel(job);

      const title = document.createElement('span');
      title.className = 'tqTitle';
      title.textContent = jobTitle(job);
      title.title = title.textContent;

      const btn = document.createElement('button');
      btn.type = 'button';
      btn.className = 'tqCancel';
      btn.textContent = '×';
      if (job.status === 'committing') {
        btn.disabled = true;
        btn.hidden = true;
      } else {
        btn.setAttribute('aria-label', job.status === 'running' ? t('transfer.cancel') : t('toast.dismiss'));
        btn.onclick = () => cancelJob(job);
      }

      top.append(badge, title, btn);

      const pct = job.totalBytes > 0
        ? Math.min(100, Math.round((job.uploadedBytes / job.totalBytes) * 100))
        : (job.status === 'done' || job.status === 'committing'
          ? 100
          : Math.round((job.completedFiles / Math.max(1, job.items.length)) * 100));

      const track = document.createElement('div');
      track.className = 'tqTrack';
      const fill = document.createElement('div');
      fill.className = 'tqFill';
      fill.style.width = `${job.status === 'done' || job.status === 'committing' ? 100 : pct}%`;
      track.append(fill);

      const meta = document.createElement('div');
      meta.className = 'tqMeta';
      const metaLeft = document.createElement('span');
      const metaRight = document.createElement('span');
      metaRight.className = 'tqMetaRight';

      if (job.status === 'running' || job.status === 'committing') {
        const sizeStr = job.totalBytes > 0
          ? `${formatBytes(job.uploadedBytes)} / ${formatBytes(job.totalBytes)}`
          : `${job.completedFiles}/${job.items.length}`;
        metaLeft.textContent = `${pct}% · ${sizeStr}`;
        const parts = [];
        const spd = formatSpeed(job.speedBps);
        const eta = formatEta(job.etaSec);
        if (spd) parts.push(spd);
        if (eta) parts.push(eta);
        metaRight.textContent = parts.join(' · ');
      } else if (job.status === 'done') {
        metaLeft.textContent = destinationDoneLabel(job);
        metaRight.textContent = formatBytes(job.totalBytes);
      } else if (job.status === 'cancelled') {
        metaLeft.textContent = t('transfer.cancelled');
      } else {
        metaLeft.textContent = job.errorMessage || t('transfer.uploadFailed');
      }

      meta.append(metaLeft, metaRight);
      row.append(top, track, meta);
      frag.append(row);
    }
    queueListEl.replaceChildren(frag);
  }

  function updateJobProgress(job) {
    let uploaded = 0;
    for (const item of job.items) uploaded += item.uploadedBytes;
    job.uploadedBytes = Math.min(job.totalBytes, uploaded);

    const now = performance.now();
    const dtMs = now - job.lastSampleAt;
    if (dtMs >= 250) {
      const deltaBytes = Math.max(0, job.uploadedBytes - job.lastSampleBytes);
      const instBps = (deltaBytes * 1000) / dtMs;
      job.speedBps = job.speedBps === 0 ? instBps : (job.speedBps * 0.7 + instBps * 0.3);
      job.lastSampleAt = now;
      job.lastSampleBytes = job.uploadedBytes;
      const remaining = Math.max(0, job.totalBytes - job.uploadedBytes);
      job.etaSec = job.speedBps > 0 ? remaining / job.speedBps : null;
    }
    if (job.showInQueue) scheduleRenderQueue();
  }

  function sendUploadXhr({ file, isDir = false, name = '', relPath, destination, destPath = '', transferId, onProgress, onRegister }) {
    return new Promise((resolve, reject) => {
      const xhr = new XMLHttpRequest();
      if (onRegister) onRegister(xhr);
      xhr.open('POST', '/api/files/upload');
      const leafName = isDir ? (name || 'folder') : (file?.name || name || 'file');
      xhr.setRequestHeader('X-Filename', encodeURIComponent(leafName));
      if (isDir) xhr.setRequestHeader('X-Entry-Type', 'directory');
      if (relPath) xhr.setRequestHeader('X-Relative-Path', encodeURIComponent(relPath));
      if (transferId) xhr.setRequestHeader('X-Transfer-Id', transferId);
      xhr.setRequestHeader('X-Destination', destination);
      if (destination === 'folder' && destPath) {
        xhr.setRequestHeader('X-Destination-Path', encodeURIComponent(destPath));
      }
      xhr.upload.onprogress = (e) => {
        if (onProgress && e.lengthComputable) onProgress(e.loaded, e.total);
      };
      xhr.onload = () => {
        if (xhr.status >= 200 && xhr.status < 300) {
          try {
            resolve(JSON.parse(xhr.responseText));
          } catch {
            resolve({ name: leafName, path: relPath || leafName });
          }
        } else {
          let message = t('transfer.uploadFailed');
          try {
            const parsed = JSON.parse(xhr.responseText);
            if (parsed?.error) message = localizeError(parsed.error, parsed.code, xhr.status);
          } catch {}
          reject(new Error(message));
        }
      };
      xhr.onerror = () => reject(new Error(t('transfer.networkError')));
      xhr.onabort = () => reject(Object.assign(new Error(t('transfer.cancelled')), { aborted: true }));
      xhr.send(isDir ? null : file);
    });
  }

  async function finalizeJob(job) {
    if (job.status !== 'running') return;
    clearTimeout(job.queueTimer);

    if (job.destination === 'clipboard' && job.failedFiles === 0 && job.clipboardPaths.size > 0) {
      job.status = 'committing';
      if (job.showInQueue) scheduleRenderQueue();
      try {
        const payload = { files: Array.from(job.clipboardPaths) };
        const commitSess = activeSessionKey();
        const sameSession = Boolean(
          commitSess && job.autoPaste?.sessionKey && commitSess === job.autoPaste.sessionKey,
        );
        const interacted = Boolean(
          job.autoPaste && stageInteractionSeq !== job.autoPaste.interactionSeq,
        );
        const windowTrack = job.autoPaste?.windowTrack || null;
        if (job.autoPaste && sameSession && (!interacted || windowTrack)) {
          payload.paste = true;
          payload.x = job.autoPaste.x;
          payload.y = job.autoPaste.y;
          if (job.autoPaste.display) payload.display = job.autoPaste.display;
          if (windowTrack) {
            payload.windowId = windowTrack.windowId;
            payload.relX = windowTrack.relX;
            payload.relY = windowTrack.relY;
            payload.winW = windowTrack.winW;
            payload.winH = windowTrack.winH;
            payload.interacted = interacted;
          }
        }
        const commitVersion = ++remoteClipboardVersion;
        cancelPendingClipboardWrite();
        pendingRemoteAfterPost = false;
        pendingRemoteAfterPostSessionKey = null;
        clipboardGetDirty = false;
        try { clipboardGetAbort?.abort(); } catch {}
        const commitRes = await api('/api/clipboard', 'POST', payload);
        job.pasted = Boolean(commitRes?.pasted);
        if (commitSess && activeSessionKey() === commitSess && commitVersion === remoteClipboardVersion) {
          remoteOwnsClipboard = false;
          leftSinceRemoteOwnership = false;
        }
      } catch (err) {
        job.failedFiles++;
        job.errorMessage = err.message;
      }
    }

    if (job.status !== 'running' && job.status !== 'committing') return;

    if (job.failedFiles > 0) {
      job.status = 'error';
      job.showInQueue = true;
      scheduleRenderQueue();
      return;
    }

    job.status = 'done';
    job.uploadedBytes = job.totalBytes;
    job.etaSec = 0;

    if (!job.showInQueue) {
      removeJob(job);
      showTransferToast(toastDoneMessage(job), { autoHideMs: 2500 });
    } else {
      scheduleRenderQueue();
      job.dismissTimer = setTimeout(() => removeJob(job), DONE_AUTO_DISMISS_MS);
    }
  }

  function pickNextPendingItem() {
    let best = null;
    for (const job of jobs) {
      if (job.status !== 'running') continue;
      for (const item of job.items) {
        if (item.status !== 'pending') continue;
        if (!best) {
          best = { job, item };
          continue;
        }
        const candSmall = item.size < SMALL_FILE_THRESHOLD;
        const bestSmall = best.item.size < SMALL_FILE_THRESHOLD;
        if (candSmall !== bestSmall) {
          if (candSmall) best = { job, item };
          continue;
        }
        if (item.size < best.item.size) {
          best = { job, item };
        }
      }
    }
    return best;
  }

  function pumpScheduler() {
    while (activeUploads < MAX_CONCURRENT_UPLOADS) {
      const next = pickNextPendingItem();
      if (!next) break;
      const { job, item } = next;
      item.status = 'uploading';
      activeUploads++;

      let xhrRef = null;
      sendUploadXhr({
        file: item.file,
        isDir: Boolean(item.isDir),
        name: item.name,
        relPath: item.relPath,
        destination: job.destination,
        destPath: job.destPath,
        transferId: job.transferId,
        onRegister: (xhr) => {
          xhrRef = xhr;
          job.xhrs.add(xhr);
        },
        onProgress: (loaded) => {
          if (job.status !== 'running') return;
          item.uploadedBytes = item.size > 0 ? Math.min(item.size, loaded) : loaded;
          updateJobProgress(job);
        },
      })
        .then((res) => {
          if (job.status !== 'running') return;
          item.status = 'done';
          item.uploadedBytes = item.size;
          job.completedFiles++;
          if (job.destination === 'clipboard') {
            if (item.isTopDir) {
              job.clipboardPaths.add(`${job.transferId}/${item.topLevel}`);
            } else {
              const stored = res?.path || `${job.transferId}/${res?.name || item.file.name}`;
              job.clipboardPaths.add(stored);
            }
          }
          updateJobProgress(job);
        })
        .catch((err) => {
          if (err?.aborted || job.status !== 'running') return;
          item.status = 'error';
          job.failedFiles++;
          if (!job.errorMessage) job.errorMessage = err.message;
          updateJobProgress(job);
        })
        .finally(() => {
          if (xhrRef) job.xhrs.delete(xhrRef);
          activeUploads = Math.max(0, activeUploads - 1);
          if (job.status === 'running' && job.completedFiles + job.failedFiles >= job.items.length) {
            void finalizeJob(job);
          }
          pumpScheduler();
        });
    }
  }

  function enqueueDropJob(items, topLevelNames, destination, { destPath = '', targetLabel = '', autoPaste = null } = {}) {
    const totalBytes = items.reduce((sum, it) => sum + it.size, 0);
    const now = performance.now();
    const isLargeOrMany = totalBytes >= TINY_JOB_MAX_BYTES || items.length >= TINY_JOB_MAX_FILES;

    const job = {
      id: ++nextJobId,
      transferId: makeTransferId(),
      destination,
      destPath,
      targetLabel,
      autoPaste,
      pasted: false,
      items,
      topLevelNames,
      totalBytes,
      uploadedBytes: 0,
      completedFiles: 0,
      failedFiles: 0,
      status: 'running',
      errorMessage: '',
      startedAt: now,
      lastSampleAt: now,
      lastSampleBytes: 0,
      speedBps: 0,
      etaSec: null,
      xhrs: new Set(),
      clipboardPaths: new Set(),
      showInQueue: isLargeOrMany,
      queueTimer: null,
      dismissTimer: null,
    };

    jobs.push(job);
    if (isLargeOrMany) {
      scheduleRenderQueue();
    } else {
      job.queueTimer = setTimeout(() => {
        if (job.status === 'running') {
          job.showInQueue = true;
          scheduleRenderQueue();
        }
      }, QUEUE_PROMOTE_MS);
    }
    pumpScheduler();
  }

  async function uploadPastedFiles(files) {
    const transferId = makeTransferId();
    const uploadedPaths = [];
    for (const file of files) {
      const res = await sendUploadXhr({
        file,
        relPath: '',
        destination: 'clipboard',
        transferId,
      });
      uploadedPaths.push(res?.path || `${transferId}/${res?.name || file.name}`);
    }
    if (uploadedPaths.length > 0) {
      await api('/api/clipboard', 'POST', { files: uploadedPaths });
    }
  }

  async function fetchClipboardJson(method = 'GET', body, signal) {
    const response = await fetch('/api/clipboard', {
      method,
      cache: 'no-store',
      headers: body === undefined ? {} : { 'Content-Type': 'application/json' },
      body: body === undefined ? undefined : JSON.stringify(body),
      signal,
    });
    const text = await response.text();
    let data;
    try {
      data = text ? JSON.parse(text) : {};
    } catch {
      throw new Error(localizeUnexpectedResponse(response.status));
    }
    if (!response.ok) {
      const error = new Error(localizeError(data.error, data.code, response.status));
      error.status = response.status;
      error.code = data.code;
      throw error;
    }
    return data;
  }

  async function syncClipboardBeforePaste(pastedPayload) {
    const sessKey = activeSessionKey();
    if (!sessKey) return false;
    if (typeof pastedPayload?.then === 'function') {
      pastedPayload = await pastedPayload;
      if (activeSessionKey() !== sessKey) return false;
      if (pastedPayload?.cancelled) return false;
    }
    await localSnapshot;
    if (activeSessionKey() !== sessKey) return false;
    if (remoteOwnsClipboard && !leftSinceRemoteOwnership) {
      await flushPendingClipboardWrite(sessKey);
      if (activeSessionKey() !== sessKey) return false;
      return true;
    }
    cancelPendingClipboardWrite();
    let local;
    if (pastedPayload !== undefined) {
      if (pastedPayload?.kind === 'files' && pastedPayload.files?.length > 0) {
        const { files } = pastedPayload;
        const sig =
          files.length === 1 && files[0].type?.startsWith('image/')
            ? await imageSig(files[0], files[0].type)
            : filesSig(files);
        local = { kind: 'files', files, sig };
      } else if (pastedPayload?.kind === 'html' && pastedPayload.html) {
        const text = pastedPayload.text || '';
        local = { kind: 'html', html: pastedPayload.html, text, sig: htmlSig(pastedPayload.html, text) };
      } else if (pastedPayload?.kind === 'text' && pastedPayload.text) {
        local = { kind: 'text', text: pastedPayload.text, sig: textSig(pastedPayload.text) };
      } else {
        local = { kind: 'empty', sig: '' };
      }
    } else {
      local = await readLocalClipboard();
    }
    if (activeSessionKey() !== sessKey) return false;
    if (!local || local.kind === 'empty') return true;
    if (remoteOwnsClipboard && !leftSinceRemoteOwnership) return true;
    if (lastLocalSig !== null && local.sig === lastLocalSig) return true;

    const runPost = async () => {
      if (activeSessionKey() !== sessKey) return false;
      await localSnapshot;
      if (clipboardWriteInFlight) {
        try { await clipboardWriteInFlight; } catch {}
      }
      if (activeSessionKey() !== sessKey) return false;
      if (remoteOwnsClipboard && !leftSinceRemoteOwnership) return true;
      if (lastLocalSig !== null && local.sig === lastLocalSig) return true;

      const postVersion = ++remoteClipboardVersion;
      cancelPendingClipboardWrite();
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      inFlightPostSig = local.sig;
      inFlightPostEchoConsumed = false;
      clipboardPostSessionKey = sessKey;
      clipboardPostInFlight++;
      try {
        if (local.kind === 'files') {
          await uploadPastedFiles(local.files);
        } else if (local.kind === 'html') {
          await fetchClipboardJson('POST', { html: local.html, text: local.text });
        } else if (local.kind === 'text') {
          await fetchClipboardJson('POST', { text: local.text });
        }
        if (activeSessionKey() !== sessKey) return false;
        if (postVersion === remoteClipboardVersion) {
          remoteOwnsClipboard = false;
          leftSinceRemoteOwnership = false;
          lastLocalSig = local.sig;
          if (!inFlightPostEchoConsumed) expectPostEcho(local.sig);
        }
        return true;
      } catch (err) {
        if (activeSessionKey() === sessKey) {
          showTransferToast(err.message, { autoHideMs: 4000 });
        }
        return false;
      } finally {
        if (inFlightPostSig === local.sig) {
          inFlightPostSig = null;
          inFlightPostEchoConsumed = false;
        }
        clipboardPostInFlight--;
        if (clipboardPostInFlight === 0) {
          clipboardPostSessionKey = null;
          if (pendingRemoteAfterPost) {
            const targetSess = pendingRemoteAfterPostSessionKey;
            const targetVersion = pendingRemoteAfterPostVersion;
            pendingRemoteAfterPost = false;
            pendingRemoteAfterPostSessionKey = null;
            if (targetSess && activeSessionKey() === targetSess && targetVersion === remoteClipboardVersion) {
              void scheduleClipboardGet(targetSess);
            }
          }
        }
      }
    };

    const next = clipboardPostChain.then(runPost, runPost);
    clipboardPostChain = next.then(() => {}, () => {});
    return next;
  }

  function snapshotLocalForRemoteOwnership(version) {
    remoteOwnsClipboard = true;
    leftSinceRemoteOwnership = Boolean(document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus()));
    localSnapshot = (async () => {
      const local = await readLocalClipboard();
      if (version === remoteClipboardVersion && local && local.kind !== 'empty') {
        lastLocalSig = local.sig;
      }
    })();
  }

  function scheduleRemoteClipboardWrite(text, version, sessKey) {
    cancelPendingClipboardWrite();
    const cur = activeSessionKey();
    if (!cur || (sessKey && cur !== sessKey)) return;
    if (version !== remoteClipboardVersion || typeof text !== 'string') return;
    if (isPostInFlightFor(cur)) return;
    const sig = textSig(text);
    if (consumeExpectedEcho(sig, cur)) return;
    clearPendingEchoes();
    remoteOwnsClipboard = true;
    leftSinceRemoteOwnership = Boolean(document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus()));
    pendingClipboardWrite = { text, version, sessKey: cur };
    clipboardWriteTimer = setTimeout(() => {
      clipboardWriteTimer = null;
      if (activeSessionKey() !== cur) {
        pendingClipboardWrite = null;
        return;
      }
      void drainClipboardWrites();
    }, 25);
  }

  async function applyRemoteClipboardText(text, version, sessKey) {
    const cur = activeSessionKey();
    if (!cur || (sessKey && cur !== sessKey)) return;
    if (version !== remoteClipboardVersion || typeof text !== 'string') return;
    if (isPostInFlightFor(cur)) return;
    const sig = textSig(text);
    const showCopyToast = () => showTransferToast(t('transfer.copiedOn', { name: getHostName() }), {
      actionLabel: t('transfer.copy'),
      onAction: () => {
        if (activeSessionKey() !== cur || version !== remoteClipboardVersion) return;
        cancelPendingClipboardWrite();
        pendingClipboardWrite = { text, version, sessKey: cur };
        void drainClipboardWrites();
      },
      autoHideMs: 5000,
    });
    if (!navigator.clipboard?.writeText || document.hidden || (typeof document.hasFocus === 'function' && !document.hasFocus())) {
      snapshotLocalForRemoteOwnership(version);
      if (navigator.clipboard?.writeText) showCopyToast();
      return;
    }
    try {
      await navigator.clipboard.writeText(text);
      if (activeSessionKey() === cur && version === remoteClipboardVersion) {
        remoteOwnsClipboard = false;
        leftSinceRemoteOwnership = false;
        lastLocalSig = sig;
      }
    } catch {
      if (activeSessionKey() !== cur || version !== remoteClipboardVersion) return;
      snapshotLocalForRemoteOwnership(version);
      showCopyToast();
    }
  }

  function scheduleClipboardGet(sessKey) {
    const cur = sessKey || activeSessionKey();
    if (!cur) return Promise.resolve();
    if (clipboardGetInFlight) {
      clipboardGetDirty = true;
      return clipboardGetInFlight;
    }
    const run = (async () => {
      while (true) {
        if (activeSessionKey() !== cur) break;
        clipboardGetDirty = false;
        const version = remoteClipboardVersion;
        const controller = new AbortController();
        clipboardGetAbort = controller;
        let data;
        try {
          data = await fetchClipboardJson('GET', undefined, controller.signal);
        } catch (err) {
          if (err?.name !== 'AbortError' && activeSessionKey() === cur && version === remoteClipboardVersion) {
            showTransferToast(err.message, { autoHideMs: 4000 });
          }
          if (!clipboardGetDirty || activeSessionKey() !== cur) break;
          continue;
        } finally {
          if (clipboardGetAbort === controller) clipboardGetAbort = null;
        }
        if (activeSessionKey() !== cur) break;
        if (clipboardGetDirty) continue;
        if (version === remoteClipboardVersion && typeof data?.text === 'string') {
          scheduleRemoteClipboardWrite(data.text, version, cur);
        }
        if (!clipboardGetDirty) break;
      }
    })();
    clipboardGetInFlight = run;
    run.finally(() => {
      if (clipboardGetInFlight === run) {
        clipboardGetInFlight = null;
        if (clipboardGetDirty && activeSessionKey()) {
          void scheduleClipboardGet();
        }
      }
    });
    return run;
  }

  async function handleRemoteMessage(msg) {
    const sessKey = activeSessionKey();
    if (!sessKey) return;
    if (msg.type === 'clipboard-rich') {
      cancelPendingClipboardWrite();
      clearPendingEchoes();
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
      return;
    }
    if (msg.type === 'clipboard-file') {
      cancelPendingClipboardWrite();
      clearPendingEchoes();
      pendingRemoteAfterPost = false;
      pendingRemoteAfterPostSessionKey = null;
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
    }
    if (msg.type === 'clipboard-text') {
      if (isPostInFlightFor(sessKey)) {
        if (typeof msg.text !== 'string' || !consumeExpectedEcho(textSig(msg.text), sessKey)) {
          pendingRemoteAfterPost = true;
          pendingRemoteAfterPostSessionKey = sessKey;
          pendingRemoteAfterPostVersion = remoteClipboardVersion;
        }
        return;
      }
      cancelPendingClipboardWrite();
      const version = ++remoteClipboardVersion;
      if (msg.fetch === true && typeof msg.text !== 'string') {
        await scheduleClipboardGet(sessKey);
        return;
      }
      clipboardGetDirty = false;
      try { clipboardGetAbort?.abort(); } catch {}
      scheduleRemoteClipboardWrite(msg.text, version, sessKey);
      return;
    }
    if (msg.type === 'clipboard-file' && msg.token && msg.name) {
      const label = t('transfer.downloadLabel', { name: msg.name, size: formatBytes(msg.size) });
      showTransferToast(label, {
        actionLabel: t('transfer.download'),
        onAction: () => {
          const link = document.createElement('a');
          link.href = '/api/files/download?token=' + encodeURIComponent(msg.token);
          link.download = msg.name;
          document.body.append(link);
          link.click();
          link.remove();
          hideTransferToast();
        },
        autoHideMs: 12000,
      });
    }
  }

  // Non-blocking compact bottom drop dock + dynamic cursor-following target badge
  const dropDock = $('dropDock');
  const dropZones = [...dropDock.querySelectorAll('.dropZone')];
  const defaultZone = dropZones.find((z) => z.dataset.dest === 'downloads') || dropZones[0] || null;
  const cursorBadge = $('dropCursorBadge');
  const cursorBadgeLabel = $('dropCursorLabel');
  let dragDepth = 0;
  let probedTarget = null;
  let lastProbeAt = 0;
  let lastProbeX = -1e9;
  let lastProbeY = -1e9;
  let probeTimer = null;
  let probeAbort = null;
  let probeInFlight = false;
  let lastDragClient = null;
  let hoveringDock = false;

  function clientToNormalized(clientX, clientY) {
    const frame = zoom?.frame || stage?.getBoundingClientRect?.();
    if (!frame || !frame.width || !frame.height) return null;
    const x = (clientX - frame.left) / frame.width;
    const y = (clientY - frame.top) / frame.height;
    if (x < 0 || x > 1 || y < 0 || y > 1) return null;
    return { x, y };
  }

  function formatBadgeLabel(target) {
    if (!target) return '';
    if (target.kind === 'folder' && target.label) return t('drop.copyToFolder', { name: target.label });
    if (target.kind === 'desktop') return t('drop.copyToDesktop');
    if (target.kind === 'app' && target.label) return t('drop.pasteInto', { name: target.label });
    return t('drop.copyToDownloads');
  }

  function positionCursorBadge(clientX, clientY) {
    if (!cursorBadge || cursorBadge.hidden) return;
    const w = cursorBadge.offsetWidth || 168;
    const h = cursorBadge.offsetHeight || 30;
    const x = Math.min(Math.max(8, clientX + 16), Math.max(8, window.innerWidth - w - 8));
    const y = Math.min(Math.max(8, clientY + 18), Math.max(8, window.innerHeight - h - 8));
    cursorBadge.style.transform = `translate3d(${Math.round(x)}px,${Math.round(y)}px,0)`;
  }

  function hideCursorBadge() {
    if (!cursorBadge) return;
    cursorBadge.classList.remove('visible');
    cursorBadge.hidden = true;
  }

  function updateCursorBadge(target) {
    if (!cursorBadge || !cursorBadgeLabel) return;
    if (dragDepth === 0 || hoveringDock || !target || !lastDragClient) {
      hideCursorBadge();
      return;
    }
    const kind = target.kind || 'downloads';
    const nextText = formatBadgeLabel(target);
    if (cursorBadge.dataset.kind !== kind) {
      cursorBadge.dataset.kind = kind;
    }
    if (cursorBadgeLabel.textContent !== nextText) {
      cursorBadgeLabel.textContent = nextText;
    }
    if (cursorBadge.hidden) {
      cursorBadge.hidden = false;
      positionCursorBadge(lastDragClient.x, lastDragClient.y);
      void cursorBadge.offsetWidth;
      cursorBadge.classList.add('visible');
    } else {
      positionCursorBadge(lastDragClient.x, lastDragClient.y);
      cursorBadge.classList.add('visible');
    }
  }

  function highlightZone(target) {
    const hovered = target?.closest?.('.dropZone') || null;
    hoveringDock = Boolean(target?.closest?.('#dropDock'));
    const hasDynamic = Boolean(probedTarget && probedTarget.kind && probedTarget.kind !== 'downloads');
    const active = hovered || (dragDepth > 0 && !hasDynamic ? defaultZone : null);
    for (const zone of dropZones) zone.classList.toggle('active', zone === active);
    if (hoveringDock) {
      hideCursorBadge();
    } else if (probedTarget) {
      updateCursorBadge(probedTarget);
    }
  }

  async function runDropProbe(clientX, clientY) {
    if (dragDepth === 0 || hoveringDock || probeInFlight) return;
    const norm = clientToNormalized(clientX, clientY);
    if (!norm) {
      probedTarget = null;
      hideCursorBadge();
      return;
    }
    lastProbeAt = performance.now();
    lastProbeX = clientX;
    lastProbeY = clientY;
    probeInFlight = true;
    const controller = new AbortController();
    probeAbort = controller;
    const displayId = getDisplay?.()?.id || '';
    const params = new URLSearchParams({
      x: norm.x.toFixed(4),
      y: norm.y.toFixed(4),
    });
    if (displayId) params.set('display', displayId);
    try {
      const res = await fetch('/api/drop-target?' + params.toString(), {
        cache: 'no-store',
        signal: controller.signal,
      });
      if (!res.ok) return;
      const data = await res.json();
      if (dragDepth === 0 || controller.signal.aborted) return;
      if (data && typeof data.kind === 'string') {
        probedTarget = {
          kind: data.kind,
          label: typeof data.label === 'string' ? data.label : '',
          path: typeof data.path === 'string' ? data.path : '',
          pasteShortcut: typeof data.pasteShortcut === 'string' ? data.pasteShortcut : '',
          trackWindow: Boolean(data.trackWindow),
          windowId: typeof data.windowId === 'string' ? data.windowId : '',
          relX: Number.isFinite(data.relX) ? data.relX : null,
          relY: Number.isFinite(data.relY) ? data.relY : null,
          winW: Number.isFinite(data.winW) ? data.winW : 0,
          winH: Number.isFinite(data.winH) ? data.winH : 0,
          norm,
          clientX,
          clientY,
          display: displayId,
        };
        if (!hoveringDock) {
          for (const zone of dropZones) {
            zone.classList.toggle('active', probedTarget.kind === 'downloads' && zone === defaultZone);
          }
          updateCursorBadge(probedTarget);
        }
      }
    } catch {
      // Ignore transient/aborted probe errors and keep current target.
    } finally {
      if (probeAbort === controller) probeAbort = null;
      probeInFlight = false;
    }
  }

  function scheduleDropProbe(clientX, clientY) {
    if (hoveringDock) return;
    const dx = clientX - lastProbeX;
    const dy = clientY - lastProbeY;
    const distSq = dx * dx + dy * dy;
    const elapsed = performance.now() - lastProbeAt;
    if (probedTarget && distSq < DROP_PROBE_MOVE_PX * DROP_PROBE_MOVE_PX && elapsed < 1000) {
      return;
    }
    if (elapsed >= DROP_PROBE_THROTTLE_MS && !probeInFlight) {
      clearTimeout(probeTimer);
      probeTimer = null;
      void runDropProbe(clientX, clientY);
      return;
    }
    if (!probeTimer) {
      const wait = Math.max(20, DROP_PROBE_THROTTLE_MS - elapsed);
      probeTimer = setTimeout(() => {
        probeTimer = null;
        if (dragDepth > 0 && !hoveringDock && lastDragClient) {
          void runDropProbe(lastDragClient.x, lastDragClient.y);
        }
      }, wait);
    }
  }

  function hasFiles(event) {
    return Array.from(event.dataTransfer?.types || []).includes('Files');
  }

  function clearDragVisuals() {
    dragDepth = 0;
    hoveringDock = false;
    lastDragClient = null;
    probedTarget = null;
    lastProbeAt = 0;
    lastProbeX = -1e9;
    lastProbeY = -1e9;
    lastDragPointerMoveAt = 0;
    clearTimeout(probeTimer);
    probeTimer = null;
    try { probeAbort?.abort(); } catch {}
    probeAbort = null;
    probeInFlight = false;
    dropDock.hidden = true;
    stage.classList.remove('drag-active');
    hideCursorBadge();
    highlightZone(null);
  }

  let lastDragPointerMoveAt = 0;
  function syncDragHoverPointer(clientX, clientY) {
    if (hoveringDock) return;
    const now = performance.now();
    if (now - lastDragPointerMoveAt < 16) return;
    const norm = clientToNormalized(clientX, clientY);
    if (!norm) return;
    lastDragPointerMoveAt = now;
    getCurrent()?.sendInput?.({
      type: 'pointer',
      action: 'move',
      x: norm.x,
      y: norm.y,
      buttons: 0,
      modifiers: 0,
    });
  }

  window.addEventListener('dragenter', (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    dragDepth++;
    dropDock.hidden = false;
    stage.classList.add('drag-active');
    lastDragClient = { x: e.clientX, y: e.clientY };
    highlightZone(e.target);
    syncDragHoverPointer(e.clientX, e.clientY);
    scheduleDropProbe(e.clientX, e.clientY);
  });
  window.addEventListener('dragover', (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    e.dataTransfer.dropEffect = 'copy';
    lastDragClient = { x: e.clientX, y: e.clientY };
    highlightZone(e.target);
    if (!hoveringDock) {
      positionCursorBadge(e.clientX, e.clientY);
      syncDragHoverPointer(e.clientX, e.clientY);
      scheduleDropProbe(e.clientX, e.clientY);
    }
  });
  window.addEventListener('dragleave', (e) => {
    if (!hasFiles(e)) return;
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0) clearDragVisuals();
  });
  async function probeDropTargetOnce(norm, displayId, timeoutMs = DROP_FINAL_PROBE_TIMEOUT_MS) {
    const controller = new AbortController();
    const timer = setTimeout(() => controller.abort(), timeoutMs);
    const params = new URLSearchParams({
      x: norm.x.toFixed(4),
      y: norm.y.toFixed(4),
    });
    if (displayId) params.set('display', displayId);
    try {
      const res = await fetch('/api/drop-target?' + params.toString(), {
        cache: 'no-store',
        signal: controller.signal,
      });
      if (!res.ok) return null;
      const data = await res.json();
      if (!data || typeof data.kind !== 'string') return null;
      return {
        kind: data.kind,
        label: typeof data.label === 'string' ? data.label : '',
        path: typeof data.path === 'string' ? data.path : '',
        pasteShortcut: typeof data.pasteShortcut === 'string' ? data.pasteShortcut : '',
        trackWindow: Boolean(data.trackWindow),
        windowId: typeof data.windowId === 'string' ? data.windowId : '',
        relX: Number.isFinite(data.relX) ? data.relX : null,
        relY: Number.isFinite(data.relY) ? data.relY : null,
        winW: Number.isFinite(data.winW) ? data.winW : 0,
        winH: Number.isFinite(data.winH) ? data.winH : 0,
        norm,
        display: displayId,
      };
    } catch {
      return null;
    } finally {
      clearTimeout(timer);
    }
  }

  window.addEventListener('drop', async (e) => {
    if (!hasFiles(e) || !getCurrent()) return;
    e.preventDefault();
    // Synchronously snapshot DataTransfer entries/files and drop coordinates before any await.
    const entries = Array.from(e.dataTransfer?.items || [])
      .map((item) => (typeof item.webkitGetAsEntry === 'function' ? item.webkitGetAsEntry() : null))
      .filter(Boolean);
    const fallbackFiles = Array.from(e.dataTransfer?.files || []);
    const zone = e.target?.closest?.('.dropZone');
    const dropX = e.clientX;
    const dropY = e.clientY;
    const dropInteractionSeq = stageInteractionSeq;
    const dropSessionKey = activeSessionKey();
    const dropNorm = zone ? null : clientToNormalized(dropX, dropY);
    const displayId = getDisplay?.()?.id || '';
    const cachedTarget = zone ? null : probedTarget;
    const wasProbeInFlight = probeInFlight;
    clearDragVisuals();

    const dropDist =
      cachedTarget &&
      Number.isFinite(cachedTarget.clientX) &&
      Number.isFinite(cachedTarget.clientY)
        ? Math.hypot(dropX - cachedTarget.clientX, dropY - cachedTarget.clientY)
        : Infinity;
    const targetIsFresh = Boolean(
      !zone &&
      dropNorm &&
      !wasProbeInFlight &&
      cachedTarget &&
      !cachedTarget.trackWindow &&
      cachedTarget.display === displayId &&
      dropDist <= DROP_STALE_PX
    );

    const [{ items, topLevelNames }, freshTarget] = await Promise.all([
      collectDroppedItems(entries, fallbackFiles),
      !zone && dropNorm
        ? (targetIsFresh ? Promise.resolve(cachedTarget) : probeDropTargetOnce(dropNorm, displayId))
        : Promise.resolve(null),
    ]);

    if (items.length === 0) {
      if (topLevelNames.length > 0) {
        showTransferToast(t('transfer.emptyFolder'), { autoHideMs: 3000 });
      }
      return;
    }

    let destination = zone?.dataset.dest || 'downloads';
    let jobOpts = {};
    const resolvedTarget = zone ? null : freshTarget;
    if (!zone && resolvedTarget) {
      if (resolvedTarget.kind === 'folder' && resolvedTarget.path) {
        destination = 'folder';
        jobOpts = { destPath: resolvedTarget.path, targetLabel: resolvedTarget.label };
      } else if (resolvedTarget.kind === 'desktop') {
        destination = 'desktop';
      } else if (resolvedTarget.kind === 'app') {
        destination = 'clipboard';
        const pt = dropNorm || resolvedTarget.norm;
        const windowTrack =
          resolvedTarget.trackWindow &&
          resolvedTarget.windowId &&
          Number.isFinite(resolvedTarget.relX) &&
          Number.isFinite(resolvedTarget.relY) &&
          resolvedTarget.winW > 0 &&
          resolvedTarget.winH > 0
            ? {
                windowId: resolvedTarget.windowId,
                relX: resolvedTarget.relX,
                relY: resolvedTarget.relY,
                winW: resolvedTarget.winW,
                winH: resolvedTarget.winH,
              }
            : null;
        jobOpts = {
          autoPaste: pt ? {
            x: pt.x,
            y: pt.y,
            display: displayId || resolvedTarget.display || '',
            appLabel: resolvedTarget.label || 'App',
            pasteShortcut: resolvedTarget.pasteShortcut || '',
            interactionSeq: dropInteractionSeq,
            sessionKey: dropSessionKey,
            windowTrack,
          } : null,
        };
      }
    }
    enqueueDropJob(items, topLevelNames, destination, jobOpts);
    if (destination === 'clipboard') {
      stage.focus({ preventScroll: true });
    }
  });

  function noteRemoteClipboardAction() {
    if (!activeSessionKey()) return;
    cancelPendingClipboardWrite();
    pendingRemoteAfterPost = false;
    pendingRemoteAfterPostSessionKey = null;
    clipboardGetDirty = false;
    try { clipboardGetAbort?.abort(); } catch {}
    snapshotLocalForRemoteOwnership(++remoteClipboardVersion);
  }

  return {
    showToast: (text, durationMs) => showTransferToast(text, { autoHideMs: durationMs }),
    syncClipboardBeforePaste,
    noteRemoteClipboardAction,
    handleRemoteMessage,
  };
}
