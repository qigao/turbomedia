#!/usr/bin/env node
'use strict';

const assert = require('node:assert/strict');
const { spawn } = require('node:child_process');
const { createHmac, randomBytes } = require('node:crypto');
const fs = require('node:fs');
const { createServer } = require('node:http');
const { connect } = require('node:net');
const os = require('node:os');
const path = require('node:path');
const { CdpClient, fetchJson, waitFor } = require('./browser_media_interop_smoke');

const room = 'mesh-smoke';
const signingKey = randomBytes(32).toString('hex');
const keyId = 'mesh-smoke-key';
const stepTimeout = 25_000;
const children = [];
const tabs = [];
let browser;
let site;
let workDir;

function start(executable, args) {
  const child = spawn(executable, args, { stdio: 'ignore', windowsHide: true });
  child.on('error', (error) => console.error(error.message));
  children.push(child);
  return child;
}

async function listen(server) {
  await new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(0, '127.0.0.1', resolve);
  });
  return server.address().port;
}

function stopServer(server) {
  return new Promise((resolve) => server.close(resolve));
}

function reachable(port) {
  return new Promise((resolve) => {
    const socket = connect(port, '127.0.0.1');
    function done(result) { socket.destroy(); resolve(result); }
    socket.once('connect', () => done(true));
    socket.once('error', () => done(false));
  });
}

function tokenFor(peerId, tokenRoom) {
  const encode = (value) => Buffer.from(JSON.stringify(value)).toString('base64url');
  const iat = Math.floor(Date.now() / 1000);
  const header = encode({ alg: 'HS256', typ: 'turbomedia-auth+jwt', kid: keyId });
  const claims = encode({ iss: 'turbomedia', aud: 'turbomedia-signaling-peer', scope: 'signaling.peer.join',
    sub: peerId, room_id: tokenRoom, participant_id: peerId, iat, exp: iat + 120 });
  const input = `${header}.${claims}`;
  const mac = createHmac('sha256', signingKey).update(input).digest('base64url');
  return `${input}.${mac}`;
}

async function evaluate(tab, expression, userGesture = false) {
  const result = await tab.send('Runtime.evaluate', { expression, userGesture, awaitPromise: true, returnByValue: true });
  if (result.exceptionDetails) throw new Error(result.exceptionDetails.exception?.description || 'Evaluation failed');
  return result.result.value;
}

async function page(cdpOrigin, origin) {
  const target = await browser.send('Target.createTarget', { url: 'about:blank' });
  const entry = await waitFor(async () => (await fetchJson(cdpOrigin + '/json/list'))
    .find((item) => item.id === target.targetId), stepTimeout, 'DevTools tab');
  const tab = new CdpClient(entry.webSocketDebuggerUrl);
  tabs.push(tab);
  await tab.send('Page.enable');
  await tab.send('Page.addScriptToEvaluateOnNewDocument', { source: `
    window.probe = { peers: [], captures: [] };
    window.RTCPeerConnection = class extends RTCPeerConnection {
      constructor(...args) { super(...args); probe.peers.push(this); }
    };
    const capture = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
    navigator.mediaDevices.getUserMedia = async (constraints) => {
      const stream = await capture(constraints);
      probe.captures.push(...stream.getTracks());
      return stream;
    };
  ` });
  await tab.send('Page.navigate', { url: origin + '/browser_mesh.html' });
  await waitFor(() => evaluate(tab, "document.readyState === 'complete' && !!document.forms.join"), stepTimeout, 'page');
  return tab;
}

function join(tab, signalingUrl, peerId, claimRoom = room, camera = true) {
  const values = { signalingUrl, room, peerId, token: tokenFor(peerId, claimRoom) };
  return evaluate(tab, `(() => {
    const fields = document.forms.join.elements;
    for (const [name, value] of Object.entries(${JSON.stringify(values)})) fields[name].value = value;
    fields.camera.checked = ${camera};
    document.querySelector('#connect').click();
  })()`, true);
}

async function media(tab, count, videoCount = count) {
  return evaluate(tab, `(async () => {
    const peers = probe.peers.filter(peer => peer.connectionState !== 'closed');
    const rows = [...document.querySelectorAll('#members article:not(:first-child)')];
    if (peers.length !== ${count} || rows.length !== ${count} ||
        rows.some(row => row.lastElementChild.textContent !== 'Direct connection')) return false;
    let withVideo = 0;
    for (const peer of peers) {
      if (peer.connectionState !== 'connected') return false;
      const stats = await peer.getStats();
      const entries = [...stats.values()];
      const transport = entries.find(report => report.type === 'transport' && report.selectedCandidatePairId);
      const pair = transport && stats.get(transport.selectedCandidatePairId);
      if (!pair || [pair.localCandidateId, pair.remoteCandidateId].some(id =>
          !stats.get(id)?.candidateType || stats.get(id)?.candidateType === 'relay')) return false;
      if (!entries.some(report => report.type === 'inbound-rtp' && report.kind === 'audio' &&
          report.totalSamplesReceived > 0 && report.totalAudioEnergy > 0)) return false;
      if (entries.some(report => report.type === 'inbound-rtp' && report.kind === 'video' && report.framesDecoded > 0)) withVideo++;
    }
    return withVideo === ${videoCount};
  })()`);
}

function leave(tab) {
  return evaluate(tab, "document.querySelector('#leave').click()", true);
}

function released(tab) {
  return evaluate(tab, `probe.peers.every(peer => peer.connectionState === 'closed') &&
    probe.captures.every(track => track.readyState === 'ended') && document.querySelector('#leave').disabled`);
}

async function expectRoomFull(signalingUrl) {
  const socket = new WebSocket(signalingUrl);
  let reply;
  socket.addEventListener('open', () => {
    const peerId = 'room-overflow';
    socket.send(JSON.stringify({ type: 'join', room, peer_id: peerId, token: tokenFor(peerId, room) }));
  }, { once: true });
  socket.addEventListener('message', ({ data }) => { reply = JSON.parse(data); }, { once: true });
  try {
    assert.deepEqual(await waitFor(() => reply, stepTimeout, 'fifth participant rejection'),
      { type: 'error', error: 'Room peer limit reached' });
  } finally {
    socket.close();
  }
}

async function main() {
  const signalBin = process.argv[2];
  const chrome = process.argv[3] || process.env.CHROME_PATH ||
    (process.platform === 'win32' ? 'C:/Program Files/Google/Chrome/Application/chrome.exe' : '/usr/bin/google-chrome');
  if (!signalBin) throw new Error('Usage: node browser_mesh_smoke.js <signaling_server> [chrome]');
  workDir = fs.mkdtempSync(path.join(os.tmpdir(), 'turbo-mesh-'));
  const probe = createServer();
  const signalPort = await listen(probe);
  await stopServer(probe);
  const config = path.join(workDir, 'signaling.toml');
  fs.writeFileSync(config, `[server]\nhost="127.0.0.1"\nport=${signalPort}\n[http_api]\nenabled=false
[limits]\nconnection_capacity=32\nmax_peers=4\n[auth]\nenabled=true\nactive_key_id="${keyId}"\nsecret="${signingKey}"\n`);
  start(path.resolve(signalBin), ['--config', config]);
  await waitFor(() => reachable(signalPort), stepTimeout, 'signaling listener');
  const signalingUrl = `ws://127.0.0.1:${signalPort}/`;
  site = createServer((request, response) => {
    if (!['/browser_mesh.html', '/browser_mesh.js'].includes(request.url)) return response.writeHead(404).end();
    response.setHeader('Content-Type', request.url.endsWith('.html') ? 'text/html' : 'text/javascript');
    response.end(fs.readFileSync(path.join(__dirname, request.url.slice(1))));
  });
  const origin = `http://127.0.0.1:${await listen(site)}`;
  const profile = path.join(workDir, 'profile');
  start(chrome, ['--headless=new', '--no-first-run', '--remote-debugging-port=0',
    '--use-fake-device-for-media-stream', '--use-fake-ui-for-media-stream', `--user-data-dir=${profile}`, 'about:blank']);
  const cdpOrigin = await waitFor(() => {
    try { return 'http://127.0.0.1:' + fs.readFileSync(path.join(profile, 'DevToolsActivePort'), 'utf8').split(/\r?\n/)[0]; }
    catch (error) { if (error.code === 'ENOENT') return false; throw error; }
  }, stepTimeout, 'Chrome debugging port');
  browser = new CdpClient((await fetchJson(cdpOrigin + '/json/version')).webSocketDebuggerUrl);

  const [a, b, c, d] = await Promise.all(Array.from({ length: 4 }, () => page(cdpOrigin, origin)));
  await join(a, signalingUrl, 'bravo');
  await join(b, signalingUrl, 'charlie');
  await waitFor(async () => (await media(a, 1)) && (await media(b, 1)), stepTimeout, 'initial pair');
  await join(c, signalingUrl, 'alpha');
  await join(d, signalingUrl, 'outside', 'another-room');
  await waitFor(() => evaluate(d, "probe.captures.length === 2 && document.querySelector('#leave').disabled"),
    stepTimeout, 'rejected wrong-room token');
  assert.equal(await released(d), true);
  await waitFor(async () => (await media(a, 2)) && (await media(b, 2)) && (await media(c, 2)),
    stepTimeout, 'three peers decoding audio and video over direct ICE pairs');
  await join(d, signalingUrl, 'delta', room, false);
  await waitFor(async () => (await media(a, 3, 2)) && (await media(b, 3, 2)) &&
    (await media(c, 3, 2)) && (await media(d, 3, 3)), stepTimeout, 'four direct participants');
  await expectRoomFull(signalingUrl);
  await Promise.all([leave(c), leave(d)]);
  await waitFor(async () => (await released(c)) && (await released(d)) &&
    (await media(a, 1)) && (await media(b, 1)),
    stepTimeout, 'remaining pair after member leaves');
  await join(c, signalingUrl, 'echo', room, false);
  await waitFor(async () => (await media(a, 2, 1)) && (await media(b, 2, 1)) && (await media(c, 2, 2)),
    stepTimeout, 'audio-only participant receiving video');
  await Promise.all([a, b, c].map(leave));
  await waitFor(async () => (await Promise.all([a, b, c].map(released))).every(Boolean), stepTimeout, 'cleanup');
  console.log('PASS signed four-party Mesh, direct audio/video, room capacity, audio-only rejoin and cleanup');
}

async function cleanup() {
  if (browser) {
    void browser.send('Browser.close').catch(() => {});
    browser.close();
  }
  for (const tab of tabs) tab.close();
  if (site) await stopServer(site);
  for (const child of children) child.kill();
  if (workDir && path.dirname(fs.realpathSync(workDir)) === fs.realpathSync(os.tmpdir()) &&
      path.basename(workDir).startsWith('turbo-mesh-')) {
    await fs.promises.rm(workDir, { recursive: true, force: true, maxRetries: 5 });
  }
}

main().catch((error) => {
  console.error(error);
  process.exitCode = 1;
}).finally(cleanup).catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
