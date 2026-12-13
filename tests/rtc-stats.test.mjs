import test from 'node:test';
import assert from 'node:assert/strict';

globalThis.window ??= { addEventListener() {}, removeEventListener() {} };
globalThis.document ??= {
  documentElement: { lang: 'en' },
  getElementById: () => null,
  addEventListener() {},
  removeEventListener() {},
};
globalThis.localStorage ??= { getItem: () => null, setItem() {}, removeItem() {} };
globalThis.sessionStorage ??= { getItem: () => null, setItem() {}, removeItem() {} };

const { summarizeRtcStats, recordRtcStats, snapshotRtcStats } = await import('../web/session.js');

test('summarizeRtcStats formats succeeded pair and video counters', () => {
  const report = new Map([
    ['in-v', { type: 'inbound-rtp', kind: 'video', bytesReceived: 452100, framesDecoded: 120 }],
    ['tr', { type: 'transport', selectedCandidatePairId: 'cp1' }],
    ['cp1', { type: 'candidate-pair', state: 'succeeded', nominated: true, localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
    ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp', address: '100.64.0.2', port: 51234 }],
    ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp', address: '100.64.0.1', port: 49152 }],
  ]);
  const out = summarizeRtcStats(report);
  assert.equal(out, 'rxBytes=452100, decFrames=120, pair=succeeded(host->host,udp), local=host/udp, remote=host/udp');
  assert.doesNotMatch(out, /100\.64\.0\./);
  assert.doesNotMatch(out, /51234|49152/);
});

test('summarizeRtcStats surfaces failed ICE pair and deduplicates candidate types', () => {
  const report = new Map([
    ['in-v', { type: 'inbound-rtp', kind: 'video', bytesReceived: 0, framesDecoded: 0 }],
    ['cp1', { type: 'candidate-pair', state: 'failed', localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
    ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
    ['lc2', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
    ['lc3', { type: 'local-candidate', candidateType: 'srflx', protocol: 'udp' }],
    ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp' }],
  ]);
  assert.equal(
    summarizeRtcStats(report),
    'rxBytes=0, decFrames=0, pair=failed(host->host,udp), local=host/udp+srflx/udp, remote=host/udp',
  );
});

test('summarizeRtcStats handles empty report without candidates', () => {
  assert.equal(
    summarizeRtcStats(new Map()),
    'rxBytes=0, decFrames=0, pair=none, local=none, remote=none',
  );
  assert.equal(summarizeRtcStats(null), null);
});

test('snapshotRtcStats reads fresh stats and falls back to cached stats on closed or slow pc', async () => {
  const cached = new Map([
    ['cp1', { type: 'candidate-pair', state: 'failed', localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
    ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
    ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp' }],
  ]);
  recordRtcStats(cached, null);

  const closedPc = { connectionState: 'closed', getStats: async () => new Map() };
  assert.equal(
    await snapshotRtcStats(closedPc, 20),
    'rxBytes=0, decFrames=0, pair=failed(host->host,udp), local=host/udp, remote=host/udp',
  );

  const slowPc = { connectionState: 'connecting', getStats: () => new Promise(() => {}) };
  assert.equal(
    await snapshotRtcStats(slowPc, 20),
    'rxBytes=0, decFrames=0, pair=failed(host->host,udp), local=host/udp, remote=host/udp',
  );

  const livePc = {
    connectionState: 'connected',
    getStats: async () => new Map([
      ['in-v', { type: 'inbound-rtp', kind: 'video', bytesReceived: 9876, framesDecoded: 0 }],
      ['cp1', { type: 'candidate-pair', state: 'succeeded', nominated: true, localCandidateId: 'lc1', remoteCandidateId: 'rc1' }],
      ['lc1', { type: 'local-candidate', candidateType: 'host', protocol: 'udp' }],
      ['rc1', { type: 'remote-candidate', candidateType: 'host', protocol: 'udp' }],
    ]),
  };
  assert.equal(
    await snapshotRtcStats(livePc, 50),
    'rxBytes=9876, decFrames=0, pair=succeeded(host->host,udp), local=host/udp, remote=host/udp',
  );
});
